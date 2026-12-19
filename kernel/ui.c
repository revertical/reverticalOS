/* ReverticalOS desktop shell
 *
 * Everything here is drawn with the software compositor in gfx.c: frosted
 * glass panels, the bottom dock, a live clock widget and a small window
 * manager with five first party apps.  The AI app is a designed shell only;
 * its model connection is wired up separately.
 */

#include "ui.h"
#include "gfx.h"
#include "gui.h"
#include "assets.h"
#include "assets_ids.h"
#include "mouse.h"
#include "usb.h"
#include "rtc.h"
#include "timer.h"
#include "serial.h"
#include "string.h"
#include "trig.h"
#include "rvfs.h"
#include "installer.h"
#include "disk.h"
#include "blk.h"
#include "ata.h"
#include "kbd.h"
#include "net.h"
#include "html.h"
#include "res.h"
#include "dl.h"
#include "wifi.h"
#include "rvmod.h"
#include "rvgui.h"
#include "proc.h"
#include "accounts.h"
#include "js.h"
#include "power.h"
#include "rvpkg.h"

/* The first-party applications get fixed slots; after them comes one slot
   per module window, so a program's window is an ordinary desktop window:
   it drags, minimises, resizes and stacks like the rest. */
#define APP_FIRSTPARTY 8
#define APP_MOD0      APP_FIRSTPARTY
#define APP_COUNT     (APP_MOD0 + RV_GUI_WINS)
#define DOCK_APPS 4
enum {
    APP_BROWSER = 0,
    APP_FILES,
    APP_SETTINGS,
    APP_AI,
    APP_INSTALLER,
    APP_CONSOLE,
    APP_DISPLAY,
    APP_DOWNLOADS
};

#define C_INK       0x16213Bu
#define C_INK_SOFT  0x5A6685u
#define C_MUTED     0x8792ACu
/* The accent is runtime state now: the colour picker in Display rewrites
   the toolkit theme and every control follows it in the same frame. */
#define C_ACCENT    (gui_theme()->accent)
#define C_TEAL      0x16C6C8u
#define C_PURPLE    0x8A5CFFu
#define C_PINK      0xE8469Fu
#define C_GREEN     0x2FBF71u
#define C_RED       0xE5484Du
#define C_PANEL     0xF3F7FEu
#define C_LINE      0xDCE4F2u

typedef struct {
    int x, y, w, h;
    int open;
    int minimized;
    char title[48];
    u64 open_time;
} Window;

typedef struct {
    int pill_x, pill_y, pill_w, pill_h;
    int logo_x, logo_y, logo_size;
    int text_x, text_baseline;
    int nav_x[4], nav_y, nav_size, nav_step;
    int dock_x, dock_y, dock_w, dock_h;
    int dock_ix[APP_COUNT], dock_iy, dock_size;
    int card_x, card_y, card_w, card_h;
    int top_x, top_y, top_w, top_h;
    int bot_x, bot_y, bot_w, bot_h;
} Layout;

static Layout L;
static Window wins[APP_COUNT];
static int zorder[APP_COUNT];

static RvImage a_logo_sm, a_logo_lg, a_wordmark;
static RvImage a_dock[APP_COUNT];
static RvImage a_nav[4];
static RvImage a_cursor, a_wifi, a_bars;

static int ui_scale = 100;
static int screen_w, screen_h;

static int nav_hover = -1;
static int dock_hover = -1;
static int close_hover = -1;
static int min_hover = -1;
static int resize_hover = -1;
static int notif_open;
static int panels_hidden;
static int drag_app = -1;
static int drag_dx, drag_dy;
static int resize_app = -1;
static int resize_w0, resize_h0, resize_mx0, resize_my0;

static int live_env = 1;
static int shortcut_hover;
static int inst_wipe_confirm;
static int inst_last_phase = INSTALL_IDLE;

#define NOTIF_MAX 8

typedef struct {
    char text[76];
    u32 color;
    u64 time;
    int read;
} Notif;

enum {
    SCREEN_DESKTOP = 0,
    SCREEN_LOGIN,
    SCREEN_LOCK,
    SCREEN_POWER,
    SCREEN_POWER_SAFE
};

#define START_ACTIONS 3
#define START_ENTRIES (APP_FIRSTPARTY + START_ACTIONS)

static int screen_mode = SCREEN_DESKTOP;
static int start_open;
static int start_hover = -1;
static int start_sel;
static int power_action;            /* 0 = shut down, 1 = restart */
static u64 power_at;

static int auth_focus;              /* login: 0 user, 1 password */
static char login_user[USER_NAME_MAX + 1];
static char login_pass[USER_PASS_MAX + 1];
static char auth_error[80];

static Notif notifs[NOTIF_MAX];
static int notif_count;
static int notif_hover = -1;
static int seen_eth;
static int seen_wifi;

static int inst_stage;              /* 0 account, 1 disk */
static int inst_focus;
static char inst_user[USER_NAME_MAX + 1];
static char inst_pass[USER_PASS_MAX + 1];
static char inst_confirm[USER_PASS_MAX + 1];
static char inst_error[80];

static void notif_push(const char *text, u32 color);
static int notif_unread(void);
static void start_power(int restart);
static void attempt_login(void);
static void attempt_unlock(void);
static void draw_start_menu(void);

static void path_copy(char *dst, const char *src, int max);
static void text_fit(const FontDef *f, int x, int baseline, const char *s,
                     int maxw, u32 color, u8 alpha);
static void files_refresh(void);
static void files_launch(int index);
static void ui_launch_module(const char *path, const char *label);
static int app_files_click(int x, int y, int w, int h, int mx, int my);
static int app_browser_click(int x, int y, int w, int h, int mx, int my);
static void browser_navigate(const char *url, int w, int record);

/* Set while a long operation pumps the desktop (a page load, an RVEX module
   running).  Input is still handled -- the pointer moves, windows drag, the
   dock works -- but anything that would re-enter the network stack or the
   module loader is remembered and run when the operation finishes. */
static int ui_busy;
static int ui_started;
static int ui_pump_depth;
static char ui_pending_url[128];
static int ui_pending_url_set;
static int browser_url_focused(void);
static int app_settings_click(int x, int y, int w, int h, int mx, int my);
static int app_display_click(int x, int y, int w, int h, int mx, int my);
static int app_downloads_click(int x, int y, int w, int h, int mx, int my);
static void app_installer_body(int x, int y, int w, int h);
static int app_installer_click(int x, int y, int w, int h, int mx, int my);
static int installed_marker(void);
static void draw_field(int x, int y, int w, int h, int focused,
                       const char *text, const char *placeholder,
                       int password);

static int last_mx = -1, last_my = -1;
static u64 last_rtc_ms;
static u64 last_anim_ms;
static u64 ui_now;

/* Dirty kinds returned by ui_update(): a pointer move only needs the cursor
   recomposited, everything else needs the scene repainted. */
#define UI_DIRTY_NONE   0
#define UI_DIRTY_SCENE  1
#define UI_DIRTY_CURSOR 2
static int cursor_pending;
static int scene_pending;

/* The pointer is composited separately from the desktop: the pixels it covers
   are saved before it is drawn and restored when it moves.  A mouse move then
   costs two tiny copies instead of a full repaint, which is what made the
   cursor lag on real hardware. */
#define CURSOR_SAVE_MAX 128
static u32 cursor_under[CURSOR_SAVE_MAX * CURSOR_SAVE_MAX];
static int cursor_saved;
static int cursor_sx, cursor_sy, cursor_sw, cursor_sh;
static int cursor_composited;

static char clock_text[12] = "10:09 AM";
static char date_text[16] = "14/11/2026";
static int clock_hour = -1, clock_minute = -1, clock_day = -1;

static const char *app_names[APP_COUNT] = {
    "Browser", "Files", "Settings", "Revertical AI", "Installer",
    "Program Output", "Display", "Downloads",
    "Program", "Program", "Program", "Program"
};

/* The title bar tint of each window: first-party apps keep theirs, module
   windows take a colour of their own so several are easy to tell apart. */
static u32 app_tint(int app)
{
    u32 tints[APP_COUNT] = {
        C_TEAL, C_ACCENT, 0x6E7E9Eu, C_PINK, 0x2F9B8Fu, 0x2FBF71u,
        0xE8A33Du, 0x3C74FFu,
        0x16C6C8u, 0x8A5CFFu, 0xE8469Fu, 0x2F9B8Fu
    };
    if (app < 0 || app >= APP_COUNT)
        return C_ACCENT;
    return tints[app];
}

static int S(int v)
{
    return (v * ui_scale + 50) / 100;
}

static int iclamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int imax(int a, int b) { return a > b ? a : b; }

/* ------------------------------------------------------------------------- */
/*  Text and lines: the drawing is in gui.lib                                */
/* ------------------------------------------------------------------------- */
/* The shell still names faces by pointer, so the app bodies read the same as
   they always have.  Everything else is the toolkit's. */
static int face_of(const FontDef *f)
{
    if (f == &g_font_ui15)
        return GUI_FONT_UI15;
    if (f == &g_font_ui15sb)
        return GUI_FONT_UI15SB;
    if (f == &g_font_title19)
        return GUI_FONT_TITLE19;
    return GUI_FONT_UI13;
}

static int tw(const FontDef *f, const char *s)
{
    return gui_text_width(face_of(f), s);
}

static void text_at(const FontDef *f, int x, int baseline, const char *s,
                    u32 color, u8 alpha)
{
    gui_text(face_of(f), x, baseline, s, color, alpha);
}

static void text_tracked(const FontDef *f, int x, int baseline, const char *s,
                         u32 color, u8 alpha, int tracking)
{
    gui_text_tracked(face_of(f), x, baseline, s, color, alpha, tracking);
}

static void text_center(const FontDef *f, int cx, int baseline, const char *s,
                        u32 color, u8 alpha)
{
    gui_text_center(face_of(f), cx, baseline, s, color, alpha);
}

static void line(int x0, int y0, int x1, int y1, u32 color, u8 alpha)
{
    gui_rule(x0, y0, x1, y1, color, alpha);
}

static void fmt_two(char *out, int v)
{
    out[0] = (char)('0' + (v / 10) % 10);
    out[1] = (char)('0' + v % 10);
}

static void clock_update(void)
{
    RtcTime t;
    rtc_read(&t);
    if (t.hour == clock_hour && t.minute == clock_minute && t.day == clock_day)
        return;
    clock_hour = t.hour;
    clock_minute = t.minute;
    clock_day = t.day;

    int h12 = t.hour % 12;
    if (h12 == 0) h12 = 12;
    clock_text[0] = (char)('0' + h12 / 10);
    clock_text[1] = (char)('0' + h12 % 10);
    clock_text[2] = ':';
    fmt_two(&clock_text[3], t.minute);
    clock_text[5] = ' ';
    clock_text[6] = t.hour >= 12 ? 'P' : 'A';
    clock_text[7] = 'M';
    clock_text[8] = 0;

    fmt_two(&date_text[0], t.day);
    date_text[2] = '/';
    fmt_two(&date_text[3], t.month);
    date_text[5] = '/';
    date_text[6] = '2';
    date_text[7] = '0';
    fmt_two(&date_text[8], t.year % 100);
    date_text[10] = 0;
}

/* ------------------------------------------------------------------------- */
/*  Glass panels                                                              */
/* ------------------------------------------------------------------------- */
static void glass(int x, int y, int w, int h, int r, int shadow)
{
    GuiRect rect = { x, y, w, h };
    gui_glass(rect, r, shadow);
}

/* ------------------------------------------------------------------------- */
/*  Layout                                                                    */
/* ------------------------------------------------------------------------- */
static void load_image(RvImage *img, u32 id)
{
    if (!asset_load(id, img)) {
        serial_write("ui: missing asset ");
        serial_dec(id);
        serial_write("\r\n");
        memset(img, 0, sizeof(*img));
    }
}

static void layout_rebuild(void)
{
    screen_w = (int)gfx.width;
    screen_h = (int)gfx.height;
    ui_scale = screen_h * 100 / 1024;
    ui_scale = iclamp(ui_scale, 80, 120);
    gui_set_scale(ui_scale);

    int pad = S(16);
    int ph = S(58);
    L.pill_h = ph;
    L.pill_y = screen_h - S(18) - ph;
    L.pill_x = S(16);
    L.logo_size = S(29);
    L.logo_x = L.pill_x + pad;
    L.logo_y = L.pill_y + (ph - L.logo_size) / 2;

    const char *name = "ReverticalOS";
    L.text_x = L.logo_x + L.logo_size + S(10);
    L.text_baseline = L.pill_y + ph / 2 + S(7);
    int name_w = tw(&g_font_title19, name);

    L.nav_size = S(23);
    L.nav_step = S(15);
    L.nav_y = L.pill_y + (ph - L.nav_size) / 2;
    int nav_start = L.text_x + name_w + S(17);
    for (int i = 0; i < 4; i++)
        L.nav_x[i] = nav_start + i * (L.nav_size + L.nav_step);
    int pill_right = L.nav_x[3] + L.nav_size + pad;
    L.pill_w = pill_right - L.pill_x;

    L.dock_size = 48;
    L.dock_h = ph;
    int gap = S(10);
    L.dock_w = S(12) * 2 + DOCK_APPS * L.dock_size + (DOCK_APPS - 1) * gap;
    L.dock_x = (screen_w - L.dock_w) / 2;
    L.dock_y = L.pill_y;
    L.dock_iy = L.dock_y + (L.dock_h - L.dock_size) / 2;
    for (int i = 0; i < APP_COUNT; i++)
        L.dock_ix[i] = L.dock_x + S(12) + i * (L.dock_size + gap);

    L.card_w = S(202);
    L.card_h = S(126);
    L.card_x = screen_w - S(18) - L.card_w;
    L.card_y = screen_h - S(18) - L.card_h;
    L.top_x = L.card_x + S(8);
    L.top_y = L.card_y + S(8);
    L.top_w = L.card_w - S(16);
    L.top_h = S(52);
    L.bot_x = L.card_x + S(8);
    L.bot_y = L.top_y + L.top_h + S(7);
    L.bot_w = L.card_w - S(16);
    L.bot_h = L.card_h - (L.bot_y - L.card_y) - S(8);
}

static void window_defaults(int app)
{
    Window *w = &wins[app];
    w->open = 0;
    w->minimized = 0;
    /* The browser opens maximized over the work area, like a desktop
       browser: full width and down to just above the dock. */
    if (app == APP_BROWSER) {
        int margin = S(12);
        int top = S(10);
        w->x = margin;
        w->y = top;
        w->w = screen_w - margin * 2;
        w->h = L.pill_y - S(10) - top;
        if (w->w < S(520)) w->w = screen_w - S(8);
        if (w->h < S(340)) w->h = screen_h - top - S(88);
        if (w->w > screen_w - S(8)) w->w = screen_w - S(8);
        if (w->h > screen_h - S(20)) w->h = screen_h - S(20);
        if (w->x < S(4)) w->x = S(4);
        if (w->y < S(4)) w->y = S(4);
        return;
    }
    w->w = S(600);
    w->h = S(412);
    if (app == APP_INSTALLER) {
        w->w = S(620);
        w->h = S(540);
    }
    if (app == APP_DISPLAY) {
        w->h = S(600);
    }
    if (w->w > screen_w - S(80)) w->w = screen_w - S(80);
    if (w->h > screen_h - S(150)) w->h = screen_h - S(150);
    int base_x = (screen_w - w->w) / 2;
    int base_y = (screen_h - w->h) / 2 - S(48);
    int offx[APP_COUNT] = { -S(56), S(56), -S(20), S(20), 0, 0, 0, 0,
                            0, 0, 0, 0 };
    int offy[APP_COUNT] = { -S(18), S(14), -S(6), S(6), 0, 0, 0, 0,
                            0, 0, 0, 0 };
    w->x = base_x + offx[app];
    w->y = base_y + offy[app];
    w->x = iclamp(w->x, S(24) - w->w, screen_w - S(24));
    w->y = iclamp(w->y, S(18), screen_h - S(110));
    w->open = 0;
    w->minimized = 0;
}

/* The smallest sensible size per application.  Below it the body has no
   room for its controls, so the resize stops rather than clipping them. */
static void min_window_size(int app, int *mw, int *mh)
{
    *mw = S(360);
    *mh = S(240);
    if (app == APP_BROWSER) {
        *mw = S(520); *mh = S(340);
    } else if (app == APP_INSTALLER) {
        *mw = S(460); *mh = S(360);
    } else if (app == APP_SETTINGS) {
        *mw = S(440); *mh = S(320);
    } else if (app == APP_DISPLAY) {
        *mw = S(440); *mh = S(460);
    } else if (app == APP_FILES) {
        *mw = S(460); *mh = S(300);
    } else if (app >= APP_MOD0) {
        *mw = S(280); *mh = S(200);
    }
}

void ui_init(void)
{
    layout_rebuild();

    load_image(&a_logo_sm, ASSET_LOGO_SM);
    load_image(&a_logo_lg, ASSET_LOGO_LG);
    load_image(&a_wordmark, ASSET_WORDMARK);
    load_image(&a_dock[APP_BROWSER], ASSET_DOCK_PLANET);
    load_image(&a_dock[APP_FILES], ASSET_DOCK_FOLDER);
    load_image(&a_dock[APP_SETTINGS], ASSET_DOCK_SETTINGS);
    load_image(&a_dock[APP_AI], ASSET_DOCK_AI);
    load_image(&a_dock[APP_INSTALLER], ASSET_DOCK_INSTALL);
    load_image(&a_nav[0], ASSET_ICON_SEARCH);
    load_image(&a_nav[1], ASSET_ICON_SWITCH);
    load_image(&a_nav[2], ASSET_ICON_FOLDER);
    load_image(&a_nav[3], ASSET_ICON_BELL);
    load_image(&a_wifi, ASSET_WIFI);
    load_image(&a_bars, ASSET_BARS);
    load_image(&a_cursor, ASSET_CURSOR);
    cursor_composited = a_cursor.pixels &&
        a_cursor.width <= CURSOR_SAVE_MAX &&
        a_cursor.height <= CURSOR_SAVE_MAX;
    cursor_saved = 0;

    for (int i = 0; i < APP_COUNT; i++) {
        window_defaults(i);
        zorder[i] = i;
    }

    files_refresh();
    live_env = !installed_marker();

    browser_navigate("about:home", wins[APP_BROWSER].w - S(28), 1);

    ui_now = timer_ms();
    last_rtc_ms = 0;
    clock_update();
    notif_open = 0;
    notif_hover = -1;
    notif_count = 0;
    panels_hidden = 0;
    drag_app = -1;
    start_open = 0;
    start_hover = -1;
    start_sel = 0;
    power_at = 0;
    power_action = 0;
    auth_focus = 0;
    auth_error[0] = 0;
    login_pass[0] = 0;
    login_user[0] = 0;
    inst_stage = 0;
    inst_focus = 0;
    inst_error[0] = 0;
    inst_user[0] = 0;
    inst_pass[0] = 0;
    inst_confirm[0] = 0;

    screen_mode = SCREEN_DESKTOP;
    if (!live_env && accounts_exists() && accounts_count() > 0) {
        accounts_get(0, login_user, sizeof(login_user));
        auth_focus = login_user[0] ? 1 : 0;
        screen_mode = SCREEN_LOGIN;
    }

    notif_push(live_env ? "Live desktop ready - installer available"
                        : "Welcome to ReverticalOS", C_ACCENT);

    NetIf *eth = net_wired();
    if (eth && eth->up && eth->ip) {
        seen_eth = 1;
        char text[72];
        int n = 0;
        const char *p = "Ethernet connected - ";
        while (*p && n < 71) text[n++] = *p++;
        const char *ip = net_ip_text(eth->ip);
        while (*ip && n < 71) text[n++] = *ip++;
        text[n] = 0;
        notif_push(text, C_TEAL);
    }
    if (wifi_connected()) {
        seen_wifi = 1;
        char text[72];
        int n = 0;
        const char *p = "Wi-Fi connected - ";
        while (*p && n < 71) text[n++] = *p++;
        const char *ssid = wifi_ssid();
        while (*ssid && n < 71) text[n++] = *ssid++;
        text[n] = 0;
        notif_push(text, C_PURPLE);
    }

    ui_started = 1;
    serial_write("ui: desktop ready\r\n");
    if (screen_mode == SCREEN_LOGIN)
        serial_write("ui: login screen\r\n");
}

/* ------------------------------------------------------------------------- */
/*  Hit testing                                                               */
/* ------------------------------------------------------------------------- */
static int point_in(int x, int y, int w, int h, int px, int py)
{
    return px >= x && py >= y && px < x + w && py < y + h;
}

static int window_visible(int app)
{
    return wins[app].open && !wins[app].minimized;
}

static int app_at(int px, int py)
{
    for (int i = 0; i < APP_COUNT; i++) {
        int app = zorder[i];
        if (!window_visible(app)) continue;
        Window *w = &wins[app];
        if (point_in(w->x, w->y, w->w, w->h, px, py))
            return app;
    }
    return -1;
}

static void focus_app(int app)
{
    int idx = 0;
    for (int i = 0; i < APP_COUNT; i++)
        if (zorder[i] == app) { idx = i; break; }
    for (int i = idx; i > 0; i--)
        zorder[i] = zorder[i - 1];
    zorder[0] = app;
}

static void toggle_app(int app)
{
    /* Revertical AI is a module: the dock and the start menu keep its icon,
       and opening it runs /System/Apps/ai.rvx.  Once its window is up the
       icon brings that window forward instead of starting a second copy. */
    if (app == APP_AI) {
        for (int i = 0; i < RV_GUI_WINS; i++) {
            RvGuiWinInfo info;
            if (!rv_gui_slot_state(i, &info) || info.closed || !info.title)
                continue;
            if (strcmp(info.title, "Revertical AI") != 0)
                continue;
            Window *mw = &wins[APP_MOD0 + i];
            if (mw->open) {
                mw->minimized = 0;
                focus_app(APP_MOD0 + i);
                return;
            }
        }
        ui_launch_module("/System/Apps/ai.rvx", app_names[APP_AI]);
        return;
    }

    Window *w = &wins[app];
    if (!w->open) {
        window_defaults(app);
        w->open = 1;
        w->open_time = ui_now;
        path_copy(w->title, app_names[app], sizeof(w->title));
    } else if (w->minimized) {
        w->minimized = 0;
        w->open_time = ui_now;
    } else if (zorder[0] == app) {
        w->minimized = 1;
        drag_app = -1;
    }
    focus_app(app);
    panels_hidden = 0;
    notif_open = 0;
}

static int any_visible_window(void)
{
    for (int i = 0; i < APP_COUNT; i++)
        if (window_visible(i)) return 1;
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Widgets                                                                   */
/* ------------------------------------------------------------------------- */
static void draw_switch(int x, int y, int on)
{
    GuiRect box = { x, y, S(38), S(20) };
    gui_switch(box, on, 0);
}

static void draw_badge(int x, int y, u32 color, int radius)
{
    gui_badge(x, y, color, radius);
}

/* ------------------------------------------------------------------------- */
/*  App: Browser                                                              */
/* ------------------------------------------------------------------------- */
#define URL_MAX 120
#define PAGE_MAX 8192
#define BODY_MAX 2097152
#define PAGE_LINES 240
#define PAGE_COLS 96
#define PAGE_LINKS 8

static char browser_url[URL_MAX] = "about:home";
static char browser_text[PAGE_MAX];
static int  browser_text_len;
static char browser_status[80] = "Ready";
static int  browser_scroll;        /* pixels in HTML mode, lines otherwise */
static int  browser_loading;
static int  browser_html;          /* current page came from html_layout() */
static int  browser_img;           /* showing one image file, not a page */
static const Img *browser_img_pic;
static char browser_img_note[64];
static int  dl_dirty = 1;          /* the Downloads list needs a refresh */
static int  browser_max_scroll;
static int  browser_html_len;
static int  browser_html_w;
static char browser_body[BODY_MAX];

static char browser_lines[PAGE_LINES][PAGE_COLS + 1];
static int  browser_line_count;

static struct {
    char label[44];
    char href[URL_MAX];
} browser_links[PAGE_LINKS];
static int browser_link_count;

static char browser_history[8][URL_MAX];
static int browser_hist_count;
static int browser_hist_pos;

static int browser_focus_url;
static int browser_url_select;   /* next typed character replaces the URL */
static int browser_field = -1;   /* text field of the page that has the caret */
static char browser_base[URL_MAX];  /* absolute URL of the page on screen */
static int browser_wrap_w;
static int browser_visible_lines = 12;

static int browser_url_focused(void)
{
    return browser_focus_url && window_visible(APP_BROWSER);
}

static void page_reset(void)
{
    browser_text_len = 0;
    browser_text[0] = 0;
    browser_link_count = 0;
    browser_scroll = 0;
    browser_line_count = 0;
}

static void page_add(const char *s)
{
    while (*s && browser_text_len < PAGE_MAX - 1) {
        browser_text[browser_text_len++] = *s++;
    }
    browser_text[browser_text_len] = 0;
}

static void page_add_line(const char *s)
{
    page_add(s);
    page_add("\n");
}

static void page_add_number(const char *prefix, u32 value)
{
    char tmp[12];
    int n = 0;
    if (!value) tmp[n++] = '0';
    while (value) {
        tmp[n++] = (char)('0' + value % 10);
        value /= 10;
    }
    page_add(prefix);
    char c[2] = { 0, 0 };
    while (n) {
        c[0] = tmp[--n];
        page_add(c);
    }
    page_add("\n");
}

static void page_add_link(const char *label, const char *href)
{
    if (browser_link_count >= PAGE_LINKS)
        return;
    int i = 0;
    while (label[i] && i < 43) {
        browser_links[browser_link_count].label[i] = label[i];
        i++;
    }
    browser_links[browser_link_count].label[i] = 0;
    i = 0;
    while (href[i] && i < URL_MAX - 1) {
        browser_links[browser_link_count].href[i] = href[i];
        i++;
    }
    browser_links[browser_link_count].href[i] = 0;
    browser_link_count++;
}

static void browser_wrap(int maxw)
{
    browser_line_count = 0;
    int i = 0;
    char line[PAGE_COLS + 1];
    int n = 0;

    while (browser_text[i] && browser_line_count < PAGE_LINES) {
        char c = browser_text[i++];
        if (c == '\n') {
            line[n] = 0;
            int q = 0;
            while (q < n && line[q] == ' ') q++;
            int k = 0;
            while (line[q + k] && k < PAGE_COLS) {
                browser_lines[browser_line_count][k] = line[q + k];
                k++;
            }
            browser_lines[browser_line_count][k] = 0;
            browser_line_count++;
            n = 0;
            continue;
        }
        line[n++] = c;
        line[n] = 0;
        if (tw(&g_font_ui13, line) > maxw && n > 1) {
            int cut = n - 1;
            while (cut > 0 && line[cut] != ' ') cut--;
            if (cut <= 0) cut = n - 1;
            line[cut] = 0;
            int k = 0;
            while (line[k] && k < PAGE_COLS) {
                browser_lines[browser_line_count][k] = line[k];
                k++;
            }
            browser_lines[browser_line_count][k] = 0;
            browser_line_count++;
            int rest = 0;
            for (int q = cut + 1; q < n; q++) line[rest++] = line[q];
            n = rest;
            if (n == 0 && browser_text[i] == ' ') i++;
        }
    }
    if (n && browser_line_count < PAGE_LINES) {
        int k = 0;
        while (line[k] && k < PAGE_COLS) {
            browser_lines[browser_line_count][k] = line[k];
            k++;
        }
        browser_lines[browser_line_count][k] = 0;
        browser_line_count++;
    }
}

static int browser_page_maxw(int w)
{
    return w - S(24);
}

static int contains_ci(const char *s, const char *needle)
{
    int n = (int)strlen(needle);
    if (!n)
        return 1;
    for (int i = 0; s[i]; i++) {
        int k = 0;
        while (needle[k] && s[i + k] &&
               ((s[i + k] | 32) == (needle[k] | 32)))
            k++;
        if (k == n)
            return 1;
    }
    return 0;
}

static int starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix) {
        char a = *s++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b || !a)
            return 0;
    }
    return 1;
}

/* Rebuild a URL with a different scheme. */
static void url_scheme_swap(char *out, int max, const char *url,
                            const char *scheme)
{
    const char *p = url;
    int k = 0;
    if (starts_with_ci(p, "http://")) p += 7;
    else if (starts_with_ci(p, "https://")) p += 8;
    while (scheme[k] && k < max - 1) { out[k] = scheme[k]; k++; }
    for (int i = 0; p[i] && k < max - 1; i++)
        out[k++] = p[i];
    out[k] = 0;
}

static void browser_about(const char *url)
{
    page_reset();
    if (strcmp(url, "about:net") == 0) {
        page_add_line("Network");
        page_add_line("=======");
        page_add_line(net_status_line());
        page_add_line("");
        NetIf *eth = net_wired();
        if (eth) {
            page_add_line("eth0 (Intel PRO/1000, e1000)");
            page_add("  MAC ");
            for (int i = 0; i < 6; i++) {
                const char *hex = "0123456789ABCDEF";
                char pair[3] = { hex[eth->mac[i] >> 4], hex[eth->mac[i] & 15], 0 };
                page_add(pair);
                if (i != 5) page_add(":");
            }
            page_add_line("");
            page_add("  IP  ");
            page_add_line(net_ip_text(eth->ip));
            page_add("  GW  ");
            page_add_line(net_ip_text(eth->gw));
            page_add("  DNS ");
            page_add_line(net_ip_text(net_dns_preferred()));
            if (eth->dns && eth->dns != net_dns_preferred()) {
                /* Kept as the fallback for networks that block outside DNS,
                   so it is worth showing rather than hiding. */
                page_add("  DHCP DNS ");
                page_add_line(net_ip_text(eth->dns));
            }
            page_add("  carrier ");
            page_add_line(net_link_text());
            page_add("  DHCP ");
            if (eth->dhcp_done && eth->ip)
                page_add_line("lease acquired");
            else if (eth->link)
                page_add_line("retrying in the background");
            else
                page_add_line("waiting for carrier");
            page_add_number("  frames in: ", eth->rx_frames);
        } else {
            page_add_line("No wired adapter detected.");
        }
        page_add_line("");
        NetIf *w = net_wifi();
        if (w) {
            page_add_line(wifi_radio_present()
                              ? "wlan0 (hardware radio, demo APs, no driver)"
                              : "wlan0 (in-kernel demo radio)");
            page_add("  IP  ");
            page_add_line(net_ip_text(w->ip));
            page_add("  state ");
            page_add_line(wifi_status());
        }
        page_add_line("");
        page_add_line("HTTP client: HTTP/1.1, GET/POST/PUT/HEAD, chunked");
        page_add_line("transfer decoding. HTTPS uses a TLS 1.2 client with");
        page_add_line("X25519, AES-128-GCM and SHA-256; certificates are not");
        page_add_line("verified, so it protects the wire, not the identity.");
    } else if (strcmp(url, "about:display") == 0) {
        page_add_line("Displays");
        page_add_line("========");
        page_add_line(gfx_mode_text());
        page_add("  framebuffer ");
        page_add_number("", gfx_framebuffer_mb());
        page_add_line(" MB");
        page_add_line("  output driven through the UEFI GOP framebuffer");
        page_add_line("");
        page_add_line("A monitor connected before power-on is driven by the");
        page_add_line("firmware, so the desktop appears on it at boot.");
        page_add_line("");
        if (gfx_can_switch()) {
            page_add_number("Firmware modes: ", (u32)gfx_mode_count());
            page_add_line("  switch them in the Display app.");
        } else {
            page_add_line("This firmware path cannot change modes after boot;");
            page_add_line("the mode is fixed until the next restart.");
        }
        page_add_line("");
        page_add_line("Plugging a monitor in while running needs a GPU driver");
        page_add_line("that reads EDID and programs the CRTC, so hotplug is");
        page_add_line("not supported.  Connect HDMI before power-on.");
    } else if (strcmp(url, "about:wifi") == 0) {
        page_add_line("Wi-Fi");
        page_add_line("=====");
        page_add_line(wifi_mode_text());
        if (wifi_radio_present()) {
            page_add("  card ");
            page_add(wifi_radio_name());
            page_add(" (");
            page_add(wifi_radio_id());
            page_add_line(")");
        }
        page_add_line("");
        page_add_line("The kernel cannot scan: enumerating real access points");
        page_add_line("needs an 802.11 driver with firmware upload, which is");
        page_add_line("not built in.  The network list in Settings is the");
        page_add_line("in-kernel demo table, and the supplicant below runs");
        page_add_line("against it, not against nearby hardware.");
        page_add_line("");
        page_add_line(wifi_status());
        if (wifi_connected()) {
            page_add_line("");
            page_add("  SSID ");
            page_add_line(wifi_ssid());
            page_add_line("  security WPA2-PSK");
            page_add_line("  PMK PBKDF2-HMAC-SHA1, 4096 rounds");
            page_add_line("  handshake four-way, HMAC-SHA1 MIC");
            page_add_line("");
            page_add_line("Open http://revertical.local/ to browse the");
            page_add_line("access point's built-in site.");
        } else {
            page_add_line("");
            page_add_line("Open Settings and connect to a network.");
        }
    } else {
        page_add_line("ReverticalOS Browser");
        page_add_line("===================");
        page_add_line("");
        page_add_line("Type an http:// or https:// address in the bar above");
        page_add_line("and press Enter.");
        page_add_line("The stack is e1000 + ARP + IPv4 + DHCP + DNS + TCP +");
        page_add_line("TLS 1.2 + HTTP/1.1, all written from scratch. HTTPS uses");
        page_add_line("ECDHE X25519, AES-128-GCM and SHA-256, and does not");
        page_add_line("verify certificates, so treat it as transport privacy"); 
        page_add_line("rather than proof of identity.");
        page_add_line("");
        page_add("Network: ");
        page_add_line(net_status_line());
        page_add_line("");
        page_add_line("Links");
        page_add_link("RevertiaNet (Wi-Fi intranet)", "http://revertical.local/");
        page_add_link("Applications on RevertiaNet", "http://revertical.local/apps");
        page_add_link("neverssl.com (wired HTTP test)", "http://neverssl.com/");
        page_add_link("api.groq.com (HTTPS test)", "https://api.groq.com/");
        page_add_link("Network details", "about:net");
        page_add_link("Wi-Fi state", "about:wifi");
        page_add_link("Displays", "about:display");
    }
}

static void browser_history_push(const char *url)
{
    if (browser_hist_count > 0 &&
        strcmp(browser_history[browser_hist_pos], url) == 0)
        return;
    if (browser_hist_pos + 1 < browser_hist_count)
        browser_hist_count = browser_hist_pos + 1;
    if (browser_hist_count >= 8) {
        for (int i = 1; i < 8; i++)
            memcpy(browser_history[i - 1], browser_history[i], URL_MAX);
        browser_hist_count = 7;
        browser_hist_pos = 6;
    }
    int i = 0;
    while (url[i] && i < URL_MAX - 1) {
        browser_history[browser_hist_count][i] = url[i];
        i++;
    }
    browser_history[browser_hist_count][i] = 0;
    browser_hist_pos = browser_hist_count;
    browser_hist_count++;
}

/* Browser page load with the current cookie jar attached.  The kernel HTTP
   client supplies the response body and final status; Set-Cookie from the
   response is fed back into the browser jar before the next request. */
static int browser_fetch_get(const char *url, int timeout_ms,
                             char *err, int errlen)
{
    static char hdr[4200];
    int hn = 0;
    const char *cookie = js_cookie_header();
    if (cookie && cookie[0]) {
        const char *p = "Cookie: ";
        for (int i = 0; p[i] && hn < (int)sizeof(hdr) - 8; i++)
            hdr[hn++] = p[i];
        for (int i = 0; cookie[i] && hn < (int)sizeof(hdr) - 8; i++)
            hdr[hn++] = cookie[i];
        hdr[hn++] = '\r';
        hdr[hn++] = '\n';
    }
    hdr[hn] = 0;

    HttpRequest req;
    req.method = "GET";
    req.host = 0;
    req.path = 0;
    req.headers = hn ? hdr : 0;
    req.body = 0;
    req.body_len = 0;
    req.out = browser_body;
    req.max = (int)sizeof(browser_body);
    req.timeout_ms = timeout_ms;

    int status = 0;
    err[0] = 0;
    int rc = net_http_request_url(url, &req, &status, err, errlen);
    if (rc < 0)
        return rc;
    const char *sc = net_http_set_cookie();
    if (sc && sc[0])
        js_set_cookie_from_header(sc);
    if (status >= 300)
        return -status;
    return rc;
}

static void browser_navigate(const char *url, int w, int record)
{
    if (!url || !url[0])
        return;

    if (ui_busy) {
        /* A link or the address bar was used while another load is running.
           Keep the last one and start it as soon as this load is done. */
        int k = 0;
        while (url[k] && k < (int)sizeof(ui_pending_url) - 1) {
            ui_pending_url[k] = url[k];
            k++;
        }
        ui_pending_url[k] = 0;
        ui_pending_url_set = 1;
        return;
    }

    int i = 0;
    while (url[i] && i < URL_MAX - 1) {
        browser_url[i] = url[i];
        i++;
    }
    browser_url[i] = 0;
    browser_url_select = 0;
    browser_field = -1;
    browser_scroll = 0;
    browser_img = 0;
    browser_img_pic = 0;
    browser_img_note[0] = 0;
    browser_loading = 1;
    {
        int n = 0;
        const char *p = "Loading ";
        while (p[n]) { browser_status[n] = p[n]; n++; }
        for (int k = 0; browser_url[k] && n < 63; k++)
            browser_status[n++] = browser_url[k];
        browser_status[n] = 0;
    }

    if (starts_with_ci(browser_url, "about:")) {
        browser_html = 0;
        {
            int k = 0;
            while (browser_url[k] && k < (int)sizeof(browser_base) - 1) {
                browser_base[k] = browser_url[k];
                k++;
            }
            browser_base[k] = 0;
        }
        browser_about(browser_url);
        int n = 0;
        const char *s = "Local page";
        while (s[n]) { browser_status[n] = s[n]; n++; }
        browser_status[n] = 0;
    } else {
        char full[URL_MAX + 8];
        if (starts_with_ci(browser_url, "http://") ||
            starts_with_ci(browser_url, "https://")) {
            memcpy(full, browser_url, (size_t)i + 1);
        } else {
            /* A bare hostname means HTTPS.  Almost every site serves it now,
               and plain port 80 is filtered on a lot of networks, so asking
               for http first costs a whole connect timeout before the retry
               below gets anywhere.  The retry still covers http-only hosts. */
            const char *scheme = "https://";
            int k = 0;
            while (scheme[k]) { full[k] = scheme[k]; k++; }
            memcpy(full + k, browser_url, (size_t)i + 1);
        }

        char err[64];
        int r = browser_fetch_get(full, 8000, err, sizeof(err));

        /* Nothing came back at all.  Plenty of hosts now answer plain HTTP
           on port 80 with a reset or a bare close, and a few only speak
           TLS.  Try the other scheme once before giving up.  A reply that
           arrived and then failed (a TLS error, say) is not retried: the
           server was reached, and a second full attempt only doubles the
           wait. */
        if (r == -1) {
            char alt[URL_MAX + 8];
            url_scheme_swap(alt, sizeof(alt), full,
                            starts_with_ci(full, "https://") ? "http://"
                                                             : "https://");
            int r2 = browser_fetch_get(alt, 10000, err, sizeof(err));
            if (r2 > -300) {
                r = r2;
                if (r2 > 0) {
                    /* Show the scheme that actually answered. */
                    int k = 0;
                    while (alt[k] && k < URL_MAX - 1) {
                        browser_url[k] = alt[k];
                        k++;
                    }
                    browser_url[k] = 0;
                }
            }
        }

        if (r > 0) {
            const char *note = "Rendering ";
            int n = 0;
            while (note[n]) { browser_status[n] = note[n]; n++; }
            for (int k = 0; browser_url[k] && n < 63; k++)
                browser_status[n++] = browser_url[k];
            browser_status[n] = 0;
            ui_pump();
            browser_html_len = r;
            browser_html_w = browser_page_maxw(w);

            /* Pull in images, stylesheets and web fonts before layout, so
               the parser already has everything the page refers to. */
            const char *ct = net_http_content_type();
            int is_img = contains_ci(ct, "image");
            if (!is_img && !contains_ci(ct, "html") && !contains_ci(ct, "text/"))
                is_img = img_format((const u8 *)browser_body, r) != 0;
            if (is_img) {
                const Img *pic = res_view_image((const u8 *)browser_body, r);
                if (pic) {
                    /* An image opened by URL is drawn, not dumped as bytes.
                       The bytes are still kept, because a link to a picture
                       is a download in this browser. */
                    char saved[DL_NAME_MAX + 1];
                    int n2 = r < BODY_MAX ? r : BODY_MAX;
                    int write = dl_save((const u8 *)browser_body, n2,
                                        browser_url, saved, sizeof(saved));
                    browser_img = 1;
                    browser_img_pic = pic;
                    browser_html = 0;
                    browser_loading = 0;
                    browser_scroll = 0;
                    browser_max_scroll = 0;
                    page_reset();
                    if (write > 0) {
                        const char *p3 = "Saved ";
                        int k3 = 0;
                        while (p3[k3]) { browser_img_note[k3] = p3[k3]; k3++; }
                        for (int i3 = 0; saved[i3] && k3 < 63; i3++)
                            browser_img_note[k3++] = saved[i3];
                        browser_img_note[k3] = 0;
                    } else {
                        const char *p3 = "Image";
                        int k3 = 0;
                        while (p3[k3]) { browser_img_note[k3] = p3[k3]; k3++; }
                        browser_img_note[k3] = 0;
                    }
                    {
                        const char *p3 = "Image ";
                        int k3 = 0;
                        while (p3[k3]) { browser_status[k3] = p3[k3]; k3++; }
                        browser_status[k3] = 0;
                        /* width x height, no printf in this kernel */
                        char num[24];
                        int n3 = 0, v = pic->w;
                        while (v) { num[n3++] = (char)('0' + v % 10); v /= 10; }
                        if (!n3) num[n3++] = '0';
                        while (n3) browser_status[k3++] = num[--n3];
                        browser_status[k3++] = 'x';
                        v = pic->h; n3 = 0;
                        while (v) { num[n3++] = (char)('0' + v % 10); v /= 10; }
                        if (!n3) num[n3++] = '0';
                        while (n3) browser_status[k3++] = num[--n3];
                        browser_status[k3] = 0;
                    }
                    if (record)
                        browser_history_push(browser_url);
                    return;
                }
                /* A format the decoder does not know (SVG, WebP): fall
                   through and keep it as a download. */
            }
            if (ct[0] && !contains_ci(ct, "html") && !contains_ci(ct, "text/")) {
                /* Not a page: keep the bytes and show where they went.  The
                   body is already in browser_body, so nothing is copied on
                   the stack. */
                char saved[DL_NAME_MAX + 1];
                int n = r < BODY_MAX ? r : BODY_MAX;
                if (dl_save((const u8 *)browser_body, n, browser_url,
                            saved, sizeof(saved)) > 0) {
                    browser_html = 0;
                    page_reset();
                    page_add_line("Downloaded");
                    page_add_line("==========");
                    page_add_line(saved);
                    page_add_line("");
                    page_add_line("The file is in /Downloads.");
                    page_add_line("Open the Downloads app to use it.");
                    browser_loading = 0;
                    if (!browser_html)
                        browser_wrap(browser_page_maxw(w));
                    if (record)
                        browser_history_push(browser_url);
                    browser_status[0] = 0;
                    {
                        const char *s2 = "Saved to /Downloads";
                        int k2 = 0;
                        while (s2[k2]) { browser_status[k2] = s2[k2]; k2++; }
                        browser_status[k2] = 0;
                    }
                    return;
                }
            }

            char base[URL_MAX + 8];
            if (starts_with_ci(browser_url, "http://") ||
                starts_with_ci(browser_url, "https://")) {
                int k = 0;
                while (browser_url[k] && k < (int)sizeof(base) - 1) {
                    base[k] = browser_url[k];
                    k++;
                }
                base[k] = 0;
            } else {
                int k = 0;
                while (full[k] && k < (int)sizeof(base) - 1) {
                    base[k] = full[k];
                    k++;
                }
                base[k] = 0;
            }

            {
                int k = 0;
                while (base[k] && k < (int)sizeof(browser_base) - 1) {
                    browser_base[k] = base[k];
                    k++;
                }
                browser_base[k] = 0;
            }
            res_reset();
            res_scan(browser_body, r, base);
            res_load(0);
            html_set_base(base);
            {
                int css_n = 0;
                const char *css = res_css(&css_n);
                html_set_external_css(css, css_n);
                html_set_css_base(res_css_base());
            }
            html_layout(browser_body, r, browser_html_w);
            {
                int esn = 0;
                const char *es = res_scripts(&esn);
                if (es && esn > 0)
                    html_append_script(es, esn);
            }
            browser_html = 1;
            browser_scroll = 0;
            /* The document is laid out, so the page's inline script can run
               and see its fields.  Timers and sockets keep running from the
               desktop loop. */
            js_load(html_scripts(), html_script_len(), browser_url);
            n = 0;
            const char *s = "Loaded ";
            while (s[n]) { browser_status[n] = s[n]; n++; }
            for (int k = 0; browser_url[k] && n < 63; k++)
                browser_status[n++] = browser_url[k];
            browser_status[n] = 0;
        } else if (r == 0) {
            browser_html = 0;
            js_reset();
            page_reset();
            page_add_line("Empty page");
            page_add_line("");
            page_add_line("The server answered, but sent no page body.");
        } else if (r <= -300) {
            browser_html = 0;
            js_reset();
            page_reset();
            page_add_line("HTTP error");
            page_add_number("Status ", (u32)(-r));
            page_add_line(browser_url);
            page_add_line("");
            page_add_line("The server answered, but not with a page.");
            page_add_line("Check the address, or try again later.");
        } else {
            browser_html = 0;
            js_reset();
            page_reset();
            page_add_line("Could not load the page");
            page_add_line("======================");
            page_add_line(browser_url);
            page_add_line("");
            page_add_line(err);
            page_add_line("");
            if (net_http_trace()[0]) {
                page_add_line("Last attempt:");
                page_add_line(net_http_trace());
                page_add_line("");
            }
            page_add_line("Check the network:");
            page_add_line(net_status_line());
            page_add_line("");
            page_add_line("Wi-Fi: ");
            page_add_line(wifi_status());
            page_add_line("");
            page_add_line("Both http:// and https:// addresses work. HTTPS");
            page_add_line("uses TLS 1.2 without certificate checks.");
        }
        browser_status[0] = 0;
        int n = 0;
        if (r >= 0) {
            const char *s = "Loaded ";
            while (s[n]) { browser_status[n] = s[n]; n++; }
        } else {
            const char *s = "Failed: ";
            while (s[n]) { browser_status[n] = s[n]; n++; }
        }
        for (int k = 0; browser_url[k] && n < 79; k++)
            browser_status[n++] = browser_url[k];
        browser_status[n] = 0;
    }

    browser_loading = 0;
    if (!browser_html)
        browser_wrap(browser_page_maxw(w));
    if (record)
        browser_history_push(browser_url);
}

/* ---- CSS gradient backgrounds ------------------------------------------ */
/* Gradients are painted over the block's area.  Linear gradients step one
   row at a time (cheap and smooth); radial glows are sampled in small tiles
   so a full-page background stays well under a millisecond per layer on
   real hardware, while tiny star dots are drawn per pixel. */

static int grad_sin_q12(int deg)
{
    deg %= 360;
    if (deg < 0) deg += 360;
    if (deg > 180) deg = 360 - deg;
    if (deg == 0 || deg == 180) return 0;
    int x = deg;
    int num = 4 * x * (180 - x);
    int den = 40500 - x * (180 - x);
    int s = (num * 4096 + den / 2) / den;
    return s > 4096 ? 4096 : s;
}

static int grad_cos_q12(int deg)
{
    return grad_sin_q12(deg + 90);
}

static u32 grad_isqrt(u32 v)
{
    u32 res = 0, bit = 1u << 30;
    while (bit > v)
        bit >>= 2;
    while (bit) {
        if (v >= res + bit) {
            v -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return res;
}

static void grad_sample(const HtmlGrad *g, int t, u32 *rgb, u8 *alpha)
{
    int n = g->stop_n;
    if (n <= 0) { *rgb = 0; *alpha = 0; return; }
    if (t < 0) t = 0;
    if (t > 4096) t = 4096;
    u32 c0 = g->stops[0].color;
    if (t <= (int)g->stops[0].pos) {
        *rgb = c0 & 0xFFFFFFu;
        *alpha = (u8)(c0 >> 24);
        return;
    }
    c0 = g->stops[n - 1].color;
    if (t >= (int)g->stops[n - 1].pos) {
        *rgb = c0 & 0xFFFFFFu;
        *alpha = (u8)(c0 >> 24);
        return;
    }
    for (int i = 0; i + 1 < n; i++) {
        int p0 = g->stops[i].pos;
        int p1 = g->stops[i + 1].pos;
        if (t < p0 || t > p1)
            continue;
        u32 a = g->stops[i].color;
        u32 b = g->stops[i + 1].color;
        int span = p1 - p0;
        int f = span > 0 ? (t - p0) * 256 / span : 256;
        int aa = (int)(a >> 24), ab = (int)(b >> 24);
        int ra = (int)((a >> 16) & 255), rb = (int)((b >> 16) & 255);
        int ga = (int)((a >> 8) & 255), gb = (int)((b >> 8) & 255);
        int ba = (int)(a & 255), bb = (int)(b & 255);
        int ao = aa + (ab - aa) * f / 256;
        int ro = ra + (rb - ra) * f / 256;
        int go = ga + (gb - ga) * f / 256;
        int bo = ba + (bb - ba) * f / 256;
        if (ao < 0) ao = 0; if (ao > 255) ao = 255;
        if (ro < 0) ro = 0; if (ro > 255) ro = 255;
        if (go < 0) go = 0; if (go > 255) go = 255;
        if (bo < 0) bo = 0; if (bo > 255) bo = 255;
        *rgb = ((u32)ro << 16) | ((u32)go << 8) | (u32)bo;
        *alpha = (u8)ao;
        return;
    }
    c0 = g->stops[n - 1].color;
    *rgb = c0 & 0xFFFFFFu;
    *alpha = (u8)(c0 >> 24);
}

static int grad_lin_t(int u, int v, int bw, int bh, int dx, int dy, int L)
{
    long long p = (long long)(u - bw) * dx + (long long)(v - bh) * dy;
    long long den = 2LL * L;
    long long q = p >= 0 ? (p + den / 2) / den : (p - den / 2) / den;
    long long t = 2048 + q;
    if (t < 0) t = 0;
    if (t > 4096) t = 4096;
    return (int)t;
}

static int grad_rad_t(int u, int v, int cpx2, int cpy2, int rx2, int ry2,
                      int circle)
{
    int dx = u - cpx2;
    int dy = v - cpy2;
    if (circle) {
        u32 d2 = (u32)(dx * dx) + (u32)(dy * dy);
        u32 dist = grad_isqrt(d2);
        u32 t = dist * 4096u / (u32)rx2;
        return t > 4096u ? 4096 : (int)t;
    }
    long long qx = (long long)dx * 4096 / rx2;
    long long qy = (long long)dy * 4096 / ry2;
    if (qx < -8192) qx = -8192;
    if (qx > 8192) qx = 8192;
    if (qy < -8192) qy = -8192;
    if (qy > 8192) qy = 8192;
    u32 q = (u32)(qx * qx + qy * qy);
    u32 t = grad_isqrt(q);
    return t > 4096u ? 4096 : (int)t;
}

static void grad_paint_layer(const HtmlGrad *g, int bx, int by, int bw, int bh)
{
    if (!g || g->stop_n == 0 || bw <= 0 || bh <= 0)
        return;
    if (bx + bw <= 0 || by + bh <= 0)
        return;
    int kind = g->kind;
    int dx = 0, dy = 0, L = 1;
    int cpx2 = 0, cpy2 = 0, rx2 = 0, ry2 = 0;
    int circle = kind == 1;
    if (kind == 0) {
        dx = grad_sin_q12(g->angle);
        dy = -grad_cos_q12(g->angle);
        long long ax = (long long)bw * (dx < 0 ? -dx : dx);
        long long ay = (long long)bh * (dy < 0 ? -dy : dy);
        L = (int)((ax + ay) >> 12);
        if (L < 1) L = 1;
    } else {
        cpx2 = bw * g->cx * 2 / 100;
        cpy2 = bh * g->cy * 2 / 100;
        if (g->rx > 0) {
            rx2 = g->rx * 2;
            ry2 = (kind == 1 ? g->rx : g->ry) * 2;
        } else {
            int mx = cpx2 > bw * 2 - cpx2 ? cpx2 : bw * 2 - cpx2;
            int my = cpy2 > bh * 2 - cpy2 ? cpy2 : bh * 2 - cpy2;
            if (mx < 1) mx = 1;
            if (my < 1) my = 1;
            if (kind == 1) {
                rx2 = (int)grad_isqrt((u32)mx * (u32)mx + (u32)my * (u32)my);
                ry2 = rx2;
            } else {
                rx2 = mx;
                ry2 = my;
            }
        }
        if (rx2 < 1) rx2 = 1;
        if (ry2 < 1) ry2 = 1;
    }

    if (kind != 0 && rx2 <= 16 && ry2 <= 16) {
        /* Tiny radial: a star dot, drawn exactly per pixel. */
        int cx = cpx2 / 2;
        int cy = cpy2 / 2;
        int rxp = rx2 / 2 + 1;
        int ryp = ry2 / 2 + 1;
        int x0 = cx - rxp, x1 = cx + rxp + 1;
        int y0 = cy - ryp, y1 = cy + ryp + 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > bw) x1 = bw;
        if (y1 > bh) y1 = bh;
        for (int py = y0; py < y1; py++) {
            for (int px = x0; px < x1; px++) {
                int t = grad_rad_t(2 * px + 1, 2 * py + 1, cpx2, cpy2,
                                   rx2, ry2, circle);
                u32 rgb; u8 a;
                grad_sample(g, t, &rgb, &a);
                if (a)
                    gfx_pixel(bx + px, by + py, rgb, a);
            }
        }
        return;
    }

    int tile = kind == 0 ? 6 : 8;
    for (int ty = 0; ty < bh; ty += tile) {
        int th = bh - ty < tile ? bh - ty : tile;
        int v = 2 * ty + th;
        for (int tx = 0; tx < bw; tx += tile) {
            int tw = bw - tx < tile ? bw - tx : tile;
            int u = 2 * tx + tw;
            int t;
            if (kind == 0)
                t = grad_lin_t(u, v, bw, bh, dx, dy, L);
            else
                t = grad_rad_t(u, v, cpx2, cpy2, rx2, ry2, circle);
            u32 rgb; u8 a;
            grad_sample(g, t, &rgb, &a);
            if (a)
                gfx_fill_rect_a(bx + tx, by + ty, tw, th, rgb, a);
        }
    }
}

void app_browser_body(int x, int y, int w, int h)
{
    if (browser_html && html_dom_dirty())
        html_relayout(browser_html_w);
    int nav_w = S(30);
    int bx = x + S(2);

    /* toolbar */
    gfx_fill_round(bx, y + S(4), nav_w, S(26), S(8), 0xFFFFFF, 200);
    int ax = bx + nav_w / 2;
    line(ax + S(4), y + S(11), ax - S(3), y + S(17), C_INK, 235);
    line(ax - S(3), y + S(17), ax + S(4), y + S(23), C_INK, 235);

    bx += nav_w + S(6);
    gfx_fill_round(bx, y + S(4), nav_w, S(26), S(8), 0xFFFFFF, 120);
    ax = bx + nav_w / 2;
    line(ax - S(4), y + S(11), ax + S(3), y + S(17), C_INK, 160);
    line(ax + S(3), y + S(17), ax - S(4), y + S(23), C_INK, 160);

    bx += nav_w + S(6);
    gfx_fill_round(bx, y + S(4), nav_w, S(26), S(8), 0xFFFFFF, 200);
    ax = bx + nav_w / 2;
    gfx_fill_round(ax - S(5), y + S(11), S(10), S(9), S(2), C_INK, 220);
    gfx_fill_rect(ax - S(3), y + S(20), S(6), S(2), C_INK);

    bx += nav_w + S(6);
    int dlb_w = S(28);
    int ubw = x + w - bx - S(2) - dlb_w - S(6);
    int focused = browser_url_focused();
    gfx_fill_round(bx, y + S(4), ubw, S(26), S(8),
                   focused ? 0xFFFFFF : 0xF2F6FD, 255);
    if (focused)
        gfx_panel(bx, y + S(4), ubw, S(26), S(8), 0xFFFFFF, 0, C_ACCENT, 200);
    const char *shown = browser_url;
    while (*shown && tw(&g_font_ui13, shown) > ubw - S(20))
        shown++;
    if (focused && browser_url_select)
        gfx_fill_round(bx + S(8), y + S(8),
                       tw(&g_font_ui13, shown) + S(4), S(18), S(4),
                       0xDAE6FF, 235);
    text_at(&g_font_ui13, bx + S(10), y + S(21), shown, C_INK, 240);
    if (focused && !browser_url_select && ((ui_now / 500) & 1)) {
        int cw = tw(&g_font_ui13, shown);
        int cx = bx + S(10) + cw;
        if (cx > bx + ubw - S(6)) cx = bx + ubw - S(6);
        gfx_fill_rect(cx + 1, y + S(8), 1, S(17), C_ACCENT);
    }

    /* Save-page button: an arrow into a tray. */
    {
        int dbx = x + w - S(2) - dlb_w;
        int dby = y + S(4);
        gfx_fill_round(dbx, dby, dlb_w, S(26), S(8), 0xFFFFFF, 200);
        int cx2 = dbx + dlb_w / 2;
        gfx_fill_rect(cx2 - S(1), dby + S(7), S(2), S(8), C_INK);
        line(cx2 - S(4), dby + S(13), cx2, dby + S(17), C_INK, 235);
        line(cx2 + S(4), dby + S(13), cx2, dby + S(17), C_INK, 235);
        gfx_fill_rect(cx2 - S(6), dby + S(19), S(12), S(2), C_INK);
    }

    text_fit(&g_font_ui13, x + S(2), y + S(44), browser_status,
             w - S(6), 0x68748F, 215);
    gfx_fill_rect(x, y + S(50), w, 1, C_LINE);

    int maxw = browser_page_maxw(w);
    int content_y = y + S(56);
    int line_h = S(17);

    if (browser_loading) {
        text_at(&g_font_ui15sb, x + S(4), content_y + S(20),
                "Loading...", C_INK, 240);
    }

    if (browser_img && browser_img_pic) {
        /* A picture opened by its URL: fit it in the page area and centre
           it, instead of laying its bytes out as text. */
        int content_h = h - (content_y - y) - S(6);
        if (content_h < S(20))
            content_h = S(20);
        int avail_w = w - S(24);
        int avail_h = content_h - S(30);
        if (avail_w < 1) avail_w = 1;
        if (avail_h < 1) avail_h = 1;
        int iw = browser_img_pic->w, ih = browser_img_pic->h;
        if (iw > avail_w) { ih = ih * avail_w / iw; iw = avail_w; }
        if (ih > avail_h) { iw = iw * avail_h / ih; ih = avail_h; }
        if (iw < 1) iw = 1;
        if (ih < 1) ih = 1;
        int ix = x + (w - iw) / 2;
        int iy = content_y + (content_h - ih) / 2;
        if (iy < content_y + S(4))
            iy = content_y + S(4);
        gfx_set_clip(x, content_y, w, content_h);
        gfx_fill_round(ix - S(6), iy - S(6), iw + S(12), ih + S(12), S(6),
                       0xFFFFFF, 80);
        RvImage rv;
        rv.width = (u32)browser_img_pic->w;
        rv.height = (u32)browser_img_pic->h;
        rv.pixels = browser_img_pic->px;
        gfx_blit_scaled(&rv, ix, iy, iw, ih);
        gfx_reset_clip();
        if (browser_img_note[0])
            text_fit(&g_font_ui13, x + S(4), y + h - S(10), browser_img_note,
                     w - S(8), 0x68748F, 200);
        return;
    }

    if (browser_html) {
        /* Reflow after a window resize, so the page uses the full width. */
        if (maxw != browser_html_w) {
            browser_html_w = maxw;
            html_layout(browser_body, browser_html_len, maxw);
            if (browser_scroll > html_page.height - (h - S(62)))
                browser_scroll = html_page.height - (h - S(62));
            if (browser_scroll < 0)
                browser_scroll = 0;
        }
        int content_h = h - (content_y - y) - S(6);
        int scroll_max = html_page.height - content_h;
        if (scroll_max < 0) scroll_max = 0;
        browser_max_scroll = scroll_max;
        if (browser_scroll > scroll_max) browser_scroll = scroll_max;
        if (browser_scroll < 0) browser_scroll = 0;
        browser_visible_lines = content_h / line_h;
        if (browser_visible_lines < 1) browser_visible_lines = 1;

        gfx_set_clip(x, content_y, w, content_h);
        int ox = x + S(4);
        int oy = content_y - browser_scroll;

        /* block backgrounds and borders sit behind the text */
        int order[HTML_BLOCKS_MAX];
        for (int i = 0; i < html_page.block_count && i < HTML_BLOCKS_MAX; i++)
            order[i] = i;
        for (int a = 1; a < html_page.block_count && a < HTML_BLOCKS_MAX; a++) {
            int key = order[a];
            int b = a - 1;
            while (b >= 0 && html_page.blocks[order[b]].z_index >
                               html_page.blocks[key].z_index) {
                order[b + 1] = order[b];
                b--;
            }
            order[b + 1] = key;
        }
        for (int oi = 0; oi < html_page.block_count; oi++) {
            int i = order[oi];
            HtmlBlock *b = &html_page.blocks[i];
            if (b->h <= 0)
                continue;
            int by = oy + b->y;
            if (by > content_y + content_h || by + (int)b->h < content_y)
                continue;
            int bx = ox + b->x;
            u32 bg_rgb = b->bg & 0xFFFFFFu;
            u8 bg_a = (u8)(b->bg >> 24);
            u32 bd_rgb = b->border & 0xFFFFFFu;
            u8 bd_a = (u8)(b->border >> 24);
            int brad = b->radius;
            if (brad == 0xFFFF)
                brad = (b->w < b->h ? (int)b->w : (int)b->h) / 2;
            if (brad > (int)b->w / 2) brad = (int)b->w / 2;
            if (brad > (int)b->h / 2) brad = (int)b->h / 2;
            if (b->has_shadow) {
                int sx = bx + (int)b->shadow_x;
                int sy = by + (int)b->shadow_y;
                u8 sa = (u8)(b->shadow_color >> 24);
                if (!sa) sa = 96;
                int spr = b->shadow_blur > b->shadow_spread ? b->shadow_blur : b->shadow_spread;
                gfx_shadow_round(sx, sy, b->w, b->h, brad, spr,
                                 b->shadow_color & 0xFFFFFFu, sa);
            }
            if (brad > 0) {
                if (b->has_bg)
                    gfx_fill_round(bx, by, b->w, b->h, brad, bg_rgb, bg_a);
                if (b->has_border) {
                    int sd = b->bsides ? b->bsides : 15;
                    if (sd == 15)
                        gfx_panel(bx, by, b->w, b->h, brad,
                                  b->has_bg ? bg_rgb : 0,
                                  b->has_bg ? bg_a : 0, bd_rgb, bd_a);
                    else {
                        if (sd & 1) gfx_fill_rect_a(bx, by, b->w, 1, bd_rgb, bd_a);
                        if (sd & 2) gfx_fill_rect_a(bx, by + b->h - 1, b->w, 1, bd_rgb, bd_a);
                        if (sd & 4) gfx_fill_rect_a(bx, by, 1, b->h, bd_rgb, bd_a);
                        if (sd & 8) gfx_fill_rect_a(bx + b->w - 1, by, 1, b->h, bd_rgb, bd_a);
                    }
                }
            } else {
                if (b->has_bg)
                    gfx_fill_rect_a(bx, by, b->w, b->h, bg_rgb, bg_a);
                if (b->has_border) {
                    int sd = b->bsides ? b->bsides : 15;
                    if (sd & 1) gfx_fill_rect_a(bx, by, b->w, 1, bd_rgb, bd_a);
                    if (sd & 2) gfx_fill_rect_a(bx, by + b->h - 1, b->w, 1, bd_rgb, bd_a);
                    if (sd & 4) gfx_fill_rect_a(bx, by, 1, b->h, bd_rgb, bd_a);
                    if (sd & 8) gfx_fill_rect_a(bx + b->w - 1, by, 1, b->h, bd_rgb, bd_a);
                }
            }
            if (b->grad_n) {
                for (int gi = (int)b->grad_n - 1; gi >= 0; gi--) {
                    int gix = b->grad[gi];
                    if (gix < html_page.grad_count)
                        grad_paint_layer(&html_page.grads[gix], bx, by,
                                         (int)b->w, (int)b->h);
                }
            }
            if (b->bg_img && b->w && b->h) {
                const Img *pic = res_image_get((int)b->bg_img - 1);
                if (pic && pic->w > 0 && pic->h > 0) {
                    RvImage rv;
                    rv.width = (u32)pic->w;
                    rv.height = (u32)pic->h;
                    rv.pixels = (u32 *)pic->px;
                    int iw = (int)b->w, ih = (int)b->h;
                    if (b->bg_fit == 1 || b->bg_fit == 2) {
                        int sx = (int)b->w * 256 / (int)pic->w;
                        int sy = (int)b->h * 256 / (int)pic->h;
                        int sc = (b->bg_fit == 1) ?
                                 (sx < sy ? sx : sy) : (sx > sy ? sx : sy);
                        if (sc < 1) sc = 1;
                        iw = (int)pic->w * sc / 256;
                        ih = (int)pic->h * sc / 256;
                        if (iw < 1) iw = 1;
                        if (ih < 1) ih = 1;
                    } else if (b->bg_fit == 3) {
                        iw = (int)b->w;
                        ih = 1;
                    } else if (b->bg_repeat != 0) {
                        iw = (int)pic->w;
                        ih = (int)pic->h;
                    }
                    int x0 = bx + ((int)b->w - iw) * (int)b->bg_pos_x / 100;
                    int y0 = by + ((int)b->h - ih) * (int)b->bg_pos_y / 100;
                    if (b->bg_repeat == 0 && b->bg_fit == 0) {
                        /* default stretch */
                        gfx_blit_scaled(&rv, bx, by, (int)b->w, (int)b->h);
                    } else if (b->bg_repeat == 1) {
                        gfx_blit_scaled(&rv, x0, y0, iw, ih);
                    } else {
                        int xs = (b->bg_repeat == 2 || b->bg_repeat == 0) ? 1 : 0;
                        int ys = (b->bg_repeat == 3 || b->bg_repeat == 0) ? 1 : 0;
                        /* tile */
                        int xi = x0;
                        while (ys ? (xi < bx + (int)b->w) : (xi == x0)) {
                            int yi = y0;
                            while (xs ? (yi < by + (int)b->h) : (yi == y0)) {
                                if (xi + iw > bx && yi + ih > by &&
                                    xi < bx + (int)b->w && yi < by + (int)b->h)
                                    gfx_blit_scaled(&rv, xi, yi, iw, ih);
                                if (!xs) break;
                                yi += ih;
                                if (ih <= 0) break;
                            }
                            if (!ys) break;
                            xi += iw;
                            if (iw <= 0) break;
                        }
                    }
                }
            }
        }

        /* What the page's text fields hold, and the caret in the one that
           has it.  Drawn after the boxes so the text sits on the white. */
        for (int i = 0; i < html_page.field_count; i++) {
            HtmlField *f = &html_page.fields[i];
            int fy = oy + f->y;
            if (fy > content_y + content_h || fy + (int)f->h < content_y)
                continue;
            char shown[sizeof(f->value)];
            int n = (int)f->len;
            for (int k = 0; k < n; k++)
                shown[k] = f->password ? '*' : f->value[k];
            shown[n] = 0;
            const FontDef *ff = html_font(HTML_FONT_BODY);
            int bx = ox + (int)f->x + S(2);
            int by = fy + ((int)f->h - (int)ff->line_height) / 2
                     + (int)ff->ascent;
            int cx = ox + (int)f->x, cy2 = fy;
            int cw = (int)f->w, ch2 = (int)f->h;
            if (cy2 < content_y) { ch2 -= content_y - cy2; cy2 = content_y; }
            if (cy2 + ch2 > content_y + content_h)
                ch2 = content_y + content_h - cy2;
            if (cw > 0 && ch2 > 0)
                gfx_set_clip(cx, cy2, cw, ch2);
            text_at(ff, bx, by, shown, 0x24304Au, 240);
            if (i == browser_field) {
                int cxp = bx + tw(ff, shown);
                gfx_fill_rect(cxp, by - (int)ff->ascent, 1,
                              (int)ff->line_height, 0x24304A);
            }
            gfx_set_clip(x, content_y, w, content_h);
        }

        for (int i = 0; i < html_page.image_count; i++) {
            HtmlImage *im = &html_page.images[i];
            int iy = oy + im->y;
            if (iy > content_y + content_h || iy + (int)im->h < content_y)
                continue;
            const Img *pic = res_image_get((int)im->img);
            if (!pic)
                continue;
            RvImage rv;
            rv.width = (u32)pic->w;
            rv.height = (u32)pic->h;
            rv.pixels = (u32 *)pic->px;
            int ix = ox + im->x, iy2 = iy, iw = (int)im->w, ih = (int)im->h;
            if (im->fit == 1 || im->fit == 2) {
                int sx = (int)im->w * 256 / (int)pic->w;
                int sy = (int)im->h * 256 / (int)pic->h;
                int sc = (im->fit == 1) ? (sx < sy ? sx : sy) : (sx > sy ? sx : sy);
                if (sc < 1) sc = 1;
                iw = (int)pic->w * sc / 256;
                ih = (int)pic->h * sc / 256;
                if (iw < 1) iw = 1;
                if (ih < 1) ih = 1;
                ix = ox + im->x + ((int)im->w - iw) * (int)im->pos_x / 100;
                iy2 = iy + ((int)im->h - ih) * (int)im->pos_y / 100;
            }
            int ob = -1, best = 0;
            for (int bi = 0; bi < html_page.block_count; bi++) {
                HtmlBlock *bb = &html_page.blocks[bi];
                if (bb->overflow != 1)
                    continue;
                int bx = ox + (int)bb->x;
                int by = oy + (int)bb->y;
                int cx = ix + iw / 2;
                int cy = iy2 + ih / 2;
                if (cx >= bx && cy >= by && cx < bx + (int)bb->w &&
                    cy < by + (int)bb->h) {
                    int area = (int)bb->w * (int)bb->h;
                    if (ob < 0 || area < best) {
                        ob = bi;
                        best = area;
                    }
                }
            }
            if (ob >= 0) {
                HtmlBlock *bb = &html_page.blocks[ob];
                gfx_set_clip(ox + (int)bb->x, oy + (int)bb->y,
                             (int)bb->w, (int)bb->h);
            }
            gfx_blit_scaled(&rv, ix, iy2, iw, ih);
            if (ob >= 0)
                gfx_set_clip(x, content_y, w, content_h);
        }

        for (int i = 0; i < html_page.line_count; i++) {
            HtmlLine *l = &html_page.lines[i];
            int ly = oy + l->y;
            if (ly + (int)l->h < content_y)
                continue;
            if (ly > content_y + content_h)
                break;
            if (l->rule) {
                gfx_fill_rect(ox + l->x, ly + l->h / 2, l->w, 1, C_LINE);
                continue;
            }
            int px = ox + l->x;
            int baseline = ly + l->ascent;
            for (int k = 0; k < l->count; k++) {
                HtmlRun *r = &html_page.runs[l->first + k];
                const FontDef *f = html_font(r->font);
                const char *t = html_page.text + r->off;
                int rw = gfx_text_width(f, t, 0);
                int ob = -1, best = 0, hasob = 0;
                for (int bi = 0; bi < html_page.block_count; bi++) {
                    HtmlBlock *bb = &html_page.blocks[bi];
                    if (bb->overflow != 1)
                        continue;
                    int bx = ox + (int)bb->x;
                    int by = oy + (int)bb->y;
                    int cx = px + rw / 2;
                    int cy = baseline;
                    if (cx >= bx && cy >= by && cx < bx + (int)bb->w &&
                        cy < by + (int)bb->h) {
                        int area = (int)bb->w * (int)bb->h;
                        if (ob < 0 || area < best) {
                            ob = bi;
                            best = area;
                        }
                    }
                }
                if (ob >= 0) {
                    HtmlBlock *bb = &html_page.blocks[ob];
                    gfx_set_clip(ox + (int)bb->x, oy + (int)bb->y,
                                 (int)bb->w, (int)bb->h);
                    hasob = 1;
                }
                if (r->bits & 8) {
                    int by = baseline - (int)f->ascent;
                    gfx_fill_rect_a(px - S(3), by, rw + S(6),
                                    (int)f->line_height, r->bg & 0xFFFFFFu,
                                    (u8)(r->bg >> 24));
                }
                if (r->bits & 4) {
                    int by = baseline - (int)f->ascent - S(2);
                    int bh = (int)f->line_height + S(2);
                    gfx_fill_round(px - S(4), by, rw + S(8), bh, S(4),
                                   0xFFFFFF, 255);
                    gfx_panel(px - S(4), by, rw + S(8), bh, S(4),
                              0xFFFFFF, 0, 0xB9C6DE, 255);
                }
                u8 ta = (u8)(r->color >> 24);
                ta = (u8)((int)ta * 240 / 255);
                text_at(f, px, baseline, t, r->color & 0xFFFFFFu, ta);
                if (r->bits & 1)
                    gfx_fill_rect_a(px, baseline + 2, rw, 1,
                                    r->color & 0xFFFFFFu,
                                    (u8)(r->color >> 24));
                if (hasob)
                    gfx_set_clip(x, content_y, w, content_h);
                px += rw;
            }
        }
        gfx_reset_clip();

        if (scroll_max > 0) {
            int sy = content_y + S(2);
            int sh = content_h - S(4);
            int th = sh * content_h / html_page.height;
            if (th < S(16)) th = S(16);
            int ty = sy + (sh - th) * browser_scroll / scroll_max;
            gfx_fill_round(x + w - S(4), sy, S(3), sh, S(2), 0xE2E9F5, 200);
            gfx_fill_round(x + w - S(4), ty, S(3), th, S(2), 0x9FB0CC, 230);
        }

        /* Stage 3: render fetched iframe documents into their boxes. */
        for (int fi = 0; fi < html_page.iframe_count; fi++) {
            int dlen = 0;
            const char *doc = 0;
            if (res_iframe_count() > fi)
                doc = res_iframe_html(fi, &dlen);
            if (!doc || dlen <= 0)
                continue;
            HtmlIframe *fr = &html_page.iframes[fi];
            int ifw = fr->w > 0 ? (int)fr->w : 300;
            int ifx = ox + (int)fr->x;
            int ify = oy + (int)fr->y;
            gfx_set_clip(ifx, ify, (int)fr->w, (int)fr->h);
            static HtmlPage saved_page;
            saved_page = html_page;
            char base[HTML_URL_MAX];
            int bk = 0;
            while (fr->src[bk] && bk < HTML_URL_MAX - 1) {
                base[bk] = fr->src[bk];
                bk++;
            }
            base[bk] = 0;
            html_set_base(base);
            html_set_css_base("");
            html_set_external_css(0, 0);
            html_layout(doc, dlen, ifw);
            for (int i2 = 0; i2 < html_page.block_count; i2++) {
                HtmlBlock *b = &html_page.blocks[i2];
                if (b->h <= 0)
                    continue;
                int by = ify + b->y;
                if (by > ify + (int)fr->h || by + (int)b->h < ify)
                    continue;
                int bx = ifx + b->x;
                if (b->has_bg)
                    gfx_fill_rect_a(bx, by, b->w, b->h,
                                    b->bg & 0xFFFFFFu, (u8)(b->bg >> 24));
                if (b->has_border) {
                    gfx_fill_rect_a(bx, by, b->w, 1,
                                    b->border & 0xFFFFFFu, (u8)(b->border >> 24));
                    gfx_fill_rect_a(bx, by + b->h - 1, b->w, 1,
                                    b->border & 0xFFFFFFu, (u8)(b->border >> 24));
                    gfx_fill_rect_a(bx, by, 1, b->h,
                                    b->border & 0xFFFFFFu, (u8)(b->border >> 24));
                    gfx_fill_rect_a(bx + b->w - 1, by, 1, b->h,
                                    b->border & 0xFFFFFFu, (u8)(b->border >> 24));
                }
            }
            for (int i2 = 0; i2 < html_page.line_count; i2++) {
                HtmlLine *l = &html_page.lines[i2];
                int ly = ify + l->y;
                if (ly + (int)l->h < ify || ly > ify + (int)fr->h)
                    continue;
                int px = ifx + l->x;
                int baseline = ly + l->ascent;
                for (int k2 = 0; k2 < l->count; k2++) {
                    HtmlRun *r = &html_page.runs[l->first + k2];
                    const FontDef *f = html_font(r->font);
                    const char *t = html_page.text + r->off;
                    int rw = gfx_text_width(f, t, 0);
                    u8 ta = (u8)(r->color >> 24);
                    ta = (u8)((int)ta * 240 / 255);
                    text_at(f, px, baseline, t, r->color & 0xFFFFFFu, ta);
                    px += rw;
                }
            }
            for (int i2 = 0; i2 < html_page.image_count; i2++) {
                HtmlImage *im = &html_page.images[i2];
                const Img *pic = res_image_get((int)im->img);
                if (!pic)
                    continue;
                RvImage rv;
                rv.width = (u32)pic->w;
                rv.height = (u32)pic->h;
                rv.pixels = (u32 *)pic->px;
                gfx_blit_scaled(&rv, ifx + im->x, ify + im->y,
                                (int)im->w, (int)im->h);
            }
            html_page = saved_page;
            html_set_base(browser_base);
        }
        gfx_reset_clip();

        return;
    }

    if (maxw != browser_wrap_w) {
        browser_wrap_w = maxw;
        browser_wrap(maxw);
    }

    int link_h = S(20);
    int link_area = browser_link_count ? (browser_link_count * link_h + S(18)) : 0;
    int content_h = h - (content_y - y) - link_area - S(6);
    int visible = content_h / line_h;
    if (visible < 1) visible = 1;
    browser_visible_lines = visible;
    browser_max_scroll = 0;

    if (browser_scroll > browser_line_count - visible)
        browser_scroll = browser_line_count - visible;
    if (browser_scroll < 0)
        browser_scroll = 0;

    gfx_set_clip(x, content_y, w, content_h);
    for (int i = 0; i < visible; i++) {
        int li = browser_scroll + i;
        if (li >= browser_line_count) break;
        u32 color = 0x3A4763;
        const char *s = browser_lines[li];
        if (s[0] == '=' && s[1] == '=') color = 0x8A94AE;
        else if (s[0] == '#' || (s[0] >= '0' && s[0] <= '9' && s[1] == '.'))
            color = 0x16213B;
        else if (s[0] == ' ' && s[1] == ' ') color = 0x58658A;
        text_at(&g_font_ui13, x + S(4), content_y + S(13) + i * line_h,
                s, color, 240);
    }
    gfx_reset_clip();

    if (browser_line_count > visible) {
        int sy = content_y + S(2);
        int sh = content_h - S(4);
        int total = browser_line_count;
        int th = sh * visible / total;
        if (th < S(16)) th = S(16);
        int ty = sy + (sh - th) * browser_scroll / (total - visible);
        gfx_fill_round(x + w - S(4), sy, S(3), sh, S(2), 0xE2E9F5, 200);
        gfx_fill_round(x + w - S(4), ty, S(3), th, S(2), 0x9FB0CC, 230);
    }

    if (browser_link_count) {
        int ly = y + h - link_area - S(2);
        gfx_fill_rect(x, ly, w, 1, C_LINE);
        text_tracked(&g_font_ui13, x + S(2), ly + S(16), "LINKS",
                     0x8A94AE, 220, 2);
        for (int i = 0; i < browser_link_count; i++) {
            int ry = ly + S(22) + i * link_h;
            int hot = 0;
            if (!browser_focus_url && mouse_x >= x && mouse_x < x + w &&
                mouse_y >= ry && mouse_y < ry + link_h)
                hot = 1;
            if (hot)
                gfx_fill_round(x, ry, w, link_h - S(2), S(5), 0xEFF4FF, 220);
            char num[6];
            num[0] = '[';
            num[1] = (char)('1' + i);
            num[2] = ']';
            num[3] = 0;
            text_at(&g_font_ui13, x + S(4), ry + S(14), num, C_ACCENT, 235);
            text_fit(&g_font_ui13, x + S(30), ry + S(14),
                     browser_links[i].label, w - S(120), C_INK, 240);
            char dest[40];
            path_copy(dest, browser_links[i].href, 39);
            text_fit(&g_font_ui13, x + w - S(6) - tw(&g_font_ui13, dest),
                     ry + S(14), dest, S(140), 0x93A0B8, 200);
        }
    }
}

/* ------------------------------------------------------------------------- */
/*  App: Browser (input)                                                      */
/* ------------------------------------------------------------------------- */
static void browser_url_trim(void)
{
    if (browser_url_select) {
        browser_url[0] = 0;
        browser_url_select = 0;
        return;
    }
    int n = (int)strlen(browser_url);
    if (n > 0) browser_url[n - 1] = 0;
}

static void browser_url_append(int c)
{
    if (browser_url_select) {
        browser_url[0] = 0;
        browser_url_select = 0;
    }
    int n = (int)strlen(browser_url);
    if (n < URL_MAX - 2) {
        browser_url[n] = (char)c;
        browser_url[n + 1] = 0;
    }
}

static void browser_scroll_step(int delta)
{
    if (browser_html) {
        browser_scroll += delta * S(24);
        if (browser_scroll > browser_max_scroll)
            browser_scroll = browser_max_scroll;
        if (browser_scroll < 0)
            browser_scroll = 0;
        return;
    }
    browser_scroll += delta;
    if (browser_scroll < 0)
        browser_scroll = 0;
    if (browser_scroll > browser_line_count - browser_visible_lines)
        browser_scroll = browser_line_count - browser_visible_lines;
    if (browser_scroll < 0)
        browser_scroll = 0;
}

static void browser_resolve(const char *href, char *out, int max);

/* Form data: a byte that means nothing special in a query string, as
   written. */
static int url_safe(int c)
{
    if (c >= 'a' && c <= 'z') return 1;
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c == '-' || c == '_' || c == '.' || c == '~';
}

/* Enter in a page's text field: submit its form.  A form without a method
   is a GET form, which is what a search box is; a POST form is sent as the
   same query string, the one difference this browser makes. */
static void browser_submit_field(int index)
{
    if (index < 0 || index >= html_page.field_count)
        return;
    HtmlField *f = &html_page.fields[index];
    char action[URL_MAX], url[URL_MAX];
    browser_resolve(f->action[0] ? f->action
                                 : (browser_base[0] ? browser_base : browser_url),
                    action, sizeof(action));
    int n = 0;
    int cut = -1;
    for (int i = 0; action[i] && n < (int)sizeof(url) - 1; i++) {
        if (action[i] == '#')
            break;
        if (action[i] == '?')
            cut = n;
        url[n++] = action[i];
    }
    if (cut >= 0)
        n = cut;
    url[n] = 0;
    if (n < (int)sizeof(url) - 1)
        url[n++] = '?';
    for (int i = 0; f->name[i] && n < (int)sizeof(url) - 3; i++) {
        int c = (u8)f->name[i];
        if (url_safe(c)) {
            url[n++] = (char)c;
        } else {
            const char *hex = "0123456789ABCDEF";
            url[n++] = '%';
            url[n++] = hex[(c >> 4) & 15];
            url[n++] = hex[c & 15];
        }
    }
    if (n < (int)sizeof(url) - 1)
        url[n++] = '=';
    for (int i = 0; i < (int)f->len && n < (int)sizeof(url) - 4; i++) {
        int c = (u8)f->value[i];
        if (c == ' ') {
            url[n++] = '+';
        } else if (url_safe(c)) {
            url[n++] = (char)c;
        } else {
            const char *hex = "0123456789ABCDEF";
            url[n++] = '%';
            url[n++] = hex[(c >> 4) & 15];
            url[n++] = hex[c & 15];
        }
    }
    url[n] = 0;
    browser_field = -1;
    browser_navigate(url, wins[APP_BROWSER].w - S(28), 1);
}

/* Resolve an href from the current page into an absolute URL. */
static void browser_resolve(const char *href, char *out, int max)
{
    int n = 0;
    if (starts_with_ci(href, "http://") || starts_with_ci(href, "https://") ||
        starts_with_ci(href, "about:")) {
        while (href[n] && n < max - 1) { out[n] = href[n]; n++; }
        out[n] = 0;
        return;
    }
    const char *base = browser_base[0] ? browser_base : browser_url;

    if (!href[0] || href[0] == '#') {
        while (base[n] && n < max - 1) { out[n] = base[n]; n++; }
        out[n] = 0;
        return;
    }

    int auth = 0;
    for (int i = 0; base[i]; i++) {
        if (base[i] == ':' && base[i + 1] == '/' && base[i + 2] == '/') {
            auth = i + 3;
            break;
        }
    }
    if (!auth) {
        out[0] = 0;
        return;
    }
    int aend = auth;
    while (base[aend] && base[aend] != '/' && base[aend] != '?' &&
           base[aend] != '#')
        aend++;

    /* //host/path keeps the scheme of the current page. */
    if (href[0] == '/' && href[1] == '/') {
        for (int i = 0; i < auth && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
        out[n] = 0;
        return;
    }

    if (href[0] == '/') {
        for (int i = 0; i < aend && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
        out[n] = 0;
        return;
    }

    /* Relative: replace everything after the last '/' of the base path. */
    int slash = -1;
    for (int i = aend; base[i] && base[i] != '?' && base[i] != '#'; i++)
        if (base[i] == '/')
            slash = i;
    if (slash >= 0) {
        for (int i = 0; i <= slash && n < max - 1; i++) out[n++] = base[i];
    } else {
        for (int i = 0; i < aend && n < max - 1; i++) out[n++] = base[i];
        if (n < max - 1) out[n++] = '/';
    }
    for (int i = 0; href[i] && n < max - 1; i++) out[n++] = href[i];
    out[n] = 0;
}
static void browser_goto_link(int index)
{
    if (index < 0 || index >= browser_link_count)
        return;
    char url[URL_MAX];
    browser_resolve(browser_links[index].href, url, sizeof(url));
    if (!url[0])
        return;
    browser_navigate(url, wins[APP_BROWSER].w - S(28), 1);
}

static int browser_link_hit(int mx, int my, int x, int y, int w, int h)
{
    if (browser_link_count == 0)
        return -1;
    int ly = y + h - (browser_link_count * S(20) + S(18)) - S(2);
    for (int i = 0; i < browser_link_count; i++) {
        int ry = ly + S(22) + i * S(20);
        if (mx >= x && mx < x + w && my >= ry && my < ry + S(20))
            return i;
    }
    return -1;
}

static int app_browser_click(int x, int y, int w, int h, int mx, int my)
{
    int nav_w = S(30);
    int step = nav_w + S(6);

    if (mx >= x + S(2) && mx < x + S(2) + nav_w &&
        my >= y + S(4) && my < y + S(30)) {
        if (browser_hist_pos > 0) {
            browser_hist_pos--;
            browser_navigate(browser_history[browser_hist_pos],
                             w, 0);
        }
        return 1;
    }
    if (mx >= x + S(2) + step && mx < x + S(2) + step + nav_w &&
        my >= y + S(4) && my < y + S(30)) {
        if (browser_hist_pos + 1 < browser_hist_count) {
            browser_hist_pos++;
            browser_navigate(browser_history[browser_hist_pos],
                             w, 0);
        }
        return 1;
    }
    if (mx >= x + S(2) + step * 2 && mx < x + S(2) + step * 2 + nav_w &&
        my >= y + S(4) && my < y + S(30)) {
        browser_navigate("about:home", w, 1);
        return 1;
    }

    int ubx = x + S(2) + step * 3;
    int dlb_w = S(28);
    int ubw = x + w - ubx - S(2) - dlb_w - S(6);
    if (mx >= ubx && mx < ubx + ubw && my >= y + S(4) && my < y + S(30)) {
        browser_focus_url = 1;
        browser_url_select = 1;
        browser_field = -1;
        return 1;
    }
    if (mx >= x + w - S(2) - dlb_w && mx < x + w - S(2) &&
        my >= y + S(4) && my < y + S(30)) {
        if (!ui_busy && browser_url[0] && !starts_with_ci(browser_url, "about:")) {
            char saved[DL_NAME_MAX + 1];
            char note[80];
            /* The browser still holds the bytes of the page it fetched, so
               saving is a write, not a second request. */
            if (browser_html_len > 0 &&
                dl_save((const u8 *)browser_body, browser_html_len, browser_url,
                        saved, sizeof(saved)) > 0) {
                int k = 0;
                const char *p2 = "Saved ";
                while (p2[k]) { note[k] = p2[k]; k++; }
                for (int i = 0; saved[i] && k < 79; i++) note[k++] = saved[i];
                note[k] = 0;
                notif_push(note, C_GREEN);
            } else {
                notif_push(dl_last()[0] ? dl_last() : "Download failed", C_RED);
            }
            dl_dirty = 1;
        }
        return 1;
    }

    if (browser_html) {
        int cy = y + S(56);
        int ch = h - S(56) - S(6);
        if (my >= cy && my < cy + ch) {
            int px = mx - (x + S(4));
            int py = my - cy + browser_scroll;
            int fi = html_field_at(px, py);
            browser_focus_url = 0;
            if (fi >= 0) {
                browser_field = fi;
                js_dom_click(fi);
                return 1;
            }
            browser_field = -1;
            if (js_dom_click_at(px, py))
                return 1;
            int li = html_hit_link(px, py);
            if (li >= 0) {
                char url[URL_MAX];
                browser_resolve(html_link_url(li), url, sizeof(url));
                if (url[0])
                    browser_navigate(url, w, 1);
            }
            return 1;
        }
    } else {
        int link = browser_link_hit(mx, my, x, y, w, h);
        if (link >= 0) {
            browser_focus_url = 0;
            browser_goto_link(link);
            return 1;
        }
    }

    if (my > y + S(50)) {
        browser_focus_url = 0;
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  App: Program Output (RVEX runner)                                         */
/* ------------------------------------------------------------------------- */
static char console_title[64] = "Program Output";
static int console_source = -1;
static int module_pid;          /* the program the console is showing */

/* Every launched program is watched until its process goes, so each one
   gets its own "finished" notice even when several run together. */
#define FOLLOW_MAX 8
static int follow_pids[FOLLOW_MAX];
static char follow_titles[FOLLOW_MAX][40];

static void follow_add(int pid, const char *title)
{
    int slot = -1;
    for (int i = 0; i < FOLLOW_MAX; i++) {
        if (follow_pids[i] == pid)
            return;                 /* already watched */
        if (follow_pids[i] == 0 && slot < 0)
            slot = i;
    }
    if (slot < 0) {
        /* Full: drop the oldest entry and reuse its slot. */
        for (int i = 1; i < FOLLOW_MAX; i++) {
            follow_pids[i - 1] = follow_pids[i];
            path_copy(follow_titles[i - 1], follow_titles[i],
                      sizeof(follow_titles[0]));
        }
        slot = FOLLOW_MAX - 1;
    }
    follow_pids[slot] = pid;
    path_copy(follow_titles[slot], title && title[0] ? title : "Program",
              sizeof(follow_titles[0]));
}

/* Module windows are desktop windows in their own slots.  The shell keeps
   the last size it synced and the owning pid, so it notices a new program,
   a window the module closed, and a window the user resized. */
static int mod_pid[RV_GUI_WINS];
static int mod_w[RV_GUI_WINS];
static int mod_h[RV_GUI_WINS];

static void module_window_place(int slot)
{
    Window *w = &wins[APP_MOD0 + slot];
    int offx = slot * S(34);
    int offy = slot * S(26);
    w->x = (screen_w - w->w) / 2 + offx;
    w->y = (screen_h - w->h) / 2 - S(40) + offy;
    w->x = iclamp(w->x, S(24) - w->w, screen_w - S(24));
    w->y = iclamp(w->y, S(18), screen_h - S(110));
}

/* Follow the module window slots: open a desktop window when a program
   opens its own, hide it when the program or the user closes it, and keep
   the size in step. */
static void module_sync(void)
{
    for (int i = 0; i < RV_GUI_WINS; i++) {
        RvGuiWinInfo info;
        Window *w = &wins[APP_MOD0 + i];
        int live = rv_gui_slot_state(i, &info);

        if (!live || info.closed) {
            if (w->open) {
                w->open = 0;
                w->minimized = 0;
            }
            mod_pid[i] = 0;
            continue;
        }

        if (mod_pid[i] != info.pid) {
            mod_pid[i] = info.pid;
            mod_w[i] = info.w;
            mod_h[i] = info.h;
            if (!w->open) {
                path_copy(w->title, info.title ? info.title : "Program",
                          sizeof(w->title));
                w->w = S(info.w) + S(28);
                w->h = S(info.h) + S(72);
                if (w->w > screen_w - S(40)) w->w = screen_w - S(40);
                if (w->h > screen_h - S(80)) w->h = screen_h - S(80);
                w->open = 1;
                w->minimized = 0;
                w->open_time = ui_now;
                module_window_place(i);
                focus_app(APP_MOD0 + i);
                /* The program draws its own window now; the text console
                   would only cover it. */
                if (module_pid == info.pid)
                    wins[APP_CONSOLE].open = 0;
            }
        } else if (info.w != mod_w[i] || info.h != mod_h[i]) {
            /* The module asked for another size: follow it. */
            mod_w[i] = info.w;
            mod_h[i] = info.h;
            w->w = S(info.w) + S(28);
            w->h = S(info.h) + S(72);
            if (w->w > screen_w - S(40)) w->w = screen_w - S(40);
            if (w->h > screen_h - S(80)) w->h = screen_h - S(80);
        }
        if (w->title[0] == 0 || strcmp(w->title, info.title) != 0)
            path_copy(w->title, info.title ? info.title : "Program",
                      sizeof(w->title));
    }
}

void app_console_body(int x, int y, int w, int h)
{
    text_at(&g_font_ui15sb, x + S(2), y + S(18), console_title, C_INK, 245);

    if (console_source < 0) {
        text_at(&g_font_ui13, x + S(2), y + S(42),
                "Open Files and double-click a .rvx executable.", C_MUTED, 215);
        text_at(&g_font_ui13, x + S(2), y + S(60),
                "RVEX images are loaded by the kernel module loader;", C_MUTED, 215);
        text_at(&g_font_ui13, x + S(2), y + S(76),
                "RVLB libraries in /System/Libs supply their imports.", C_MUTED, 215);
        return;
    }

    if (console_source == 0) {
        text_at(&g_font_ui13, x + S(2), y + S(40), "rvmod error:", C_RED, 235);
        text_at(&g_font_ui13, x + S(2), y + S(58), rvmod_error(), 0x9B2C31, 235);
        return;
    }

    gfx_panel(x, y + S(28), w, h - S(34), S(9), 0x0B1424, 250, 0x24314D, 220);
    gfx_set_clip(x, y + S(28), w, h - S(34));

    const char *text = rvmod_output_of(module_pid);
    int line = 0;
    int col = 0;
    int line_h = S(15);
    int max_cols = (w - S(16)) / imax(1, S(7));
    if (max_cols < 8) max_cols = 8;
    (void)max_cols;

    int ty = y + S(46);
    char buf[PAGE_COLS + 1];
    for (int i = 0; text[i] && line < 40; i++) {
        char c = text[i];
        if (c == '\n') {
            buf[col] = 0;
            text_at(&g_font_ui13, x + S(8), ty + line * line_h, buf,
                    0xBFE3FF, 240);
            line++;
            col = 0;
            continue;
        }
        if (c == '\t') c = ' ';
        if (col < PAGE_COLS) buf[col++] = c;
        if (col >= (w - S(16)) / imax(1, S(7))) {
            buf[col] = 0;
            text_at(&g_font_ui13, x + S(8), ty + line * line_h, buf,
                    0xBFE3FF, 240);
            line++;
            col = 0;
            if (line >= 40) break;
        }
    }
    if (col && line < 40) {
        buf[col] = 0;
        text_at(&g_font_ui13, x + S(8), ty + line * line_h, buf,
                0xBFE3FF, 240);
    }
    gfx_reset_clip();

    text_at(&g_font_ui13, x + S(2), y + h - S(4),
            "RVEX module ran in ring 0 on a private stack", 0x8A94AE, 200);
}

/* ------------------------------------------------------------------------- */
/*  App: Files                                                                */
/* ------------------------------------------------------------------------- */
static void folder_tile(int x, int y, int size, u32 tint)
{
    gfx_fill_round(x, y, size, size, S(8), tint, 60);
    gfx_fill_round(x + size / 4, y + size / 3, size / 2, size / 3,
                   S(3), tint, 220);
    gfx_fill_round(x + size / 4, y + size / 2, size / 2, size / 3,
                   S(3), tint, 255);
}

static void doc_tile(int x, int y, int size)
{
    gfx_fill_round(x, y, size, size, S(6), 0xFFFFFF, 235);
    gfx_fill_round(x + size / 4, y + size / 5, size / 2, S(2),
                   S(1), 0xB9C5DA, 255);
    gfx_fill_round(x + size / 4, y + size / 2, size / 2, S(2),
                   S(1), 0xB9C5DA, 255);
    gfx_fill_round(x + size / 4, y + size * 3 / 5, size / 3, S(2),
                   S(1), 0xB9C5DA, 255);
}

static void path_copy(char *dst, const char *src, int max)
{
    int i = 0;
    while (src[i] && i < max - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static void path_join(char *out, const char *dir, const char *name)
{
    int n = 0;
    while (dir[n] && n < 120) {
        out[n] = dir[n];
        n++;
    }
    if (n == 0 || out[n - 1] != '/')
        out[n++] = '/';
    int i = 0;
    while (name[i] && n < 158) out[n++] = name[i++];
    out[n] = 0;
}

static void text_fit(const FontDef *f, int x, int baseline, const char *s,
                     int maxw, u32 color, u8 alpha)
{
    if (tw(f, s) <= maxw) {
        text_at(f, x, baseline, s, color, alpha);
        return;
    }
    char buf[68];
    int n = 0;
    int len = (int)strlen(s);
    if (len > 63) len = 63;
    while (n < len) {
        buf[n] = s[n];
        buf[n + 1] = 0;
        if (tw(f, buf) > maxw - tw(f, "...")) break;
        n++;
    }
    buf[n] = 0;
    int k = 0;
    while (k < 3) buf[n++] = '.', k++;
    buf[n] = 0;
    text_at(f, x, baseline, buf, color, alpha);
}

static int draw_wrapped(const FontDef *f, int x, int y, int maxw,
                        const char *s, u32 color, u8 alpha, int line_h,
                        int max_lines)
{
    char line[128];
    int n = 0, lines = 0;
    int cx = x;
    int i = 0;

    while (s[i] && lines < max_lines) {
        char word[64];
        int wn = 0;
        if (s[i] == '\n') {
            line[n] = 0;
            if (n) text_at(f, x, y + lines * line_h, line, color, alpha);
            lines++;
            n = 0;
            cx = x;
            i++;
            continue;
        }
        while (s[i] && s[i] != ' ' && s[i] != '\n' && wn < 62) word[wn++] = s[i++];
        word[wn] = 0;
        int ww = tw(f, word);
        if (ww > maxw) ww = maxw;
        int space = n ? tw(f, " ") : 0;
        if (n && cx + space + ww > x + maxw) {
            line[n] = 0;
            text_at(f, x, y + lines * line_h, line, color, alpha);
            lines++;
            n = 0;
            cx = x;
            if (lines >= max_lines) break;
            space = 0;
        }
        if (n && space) {
            if (n < 126) line[n++] = ' ';
            cx += space;
        }
        for (int k = 0; k < wn && n < 126; k++) line[n++] = word[k];
        cx += ww;
        while (s[i] == ' ') i++;
    }
    if (n && lines < max_lines) {
        line[n] = 0;
        text_at(f, x, y + lines * line_h, line, color, alpha);
        lines++;
    }
    return lines;
}

static void fmt_size(char *out, u32 bytes)
{
    if (bytes >= 1024u * 1024u) {
        u32 whole = bytes / (1024u * 1024u);
        u32 frac = (bytes / (1024u * 102u)) % 10u;
        out[0] = (char)('0' + (whole / 10) % 10);
        out[1] = (char)('0' + whole % 10);
        out[2] = '.';
        out[3] = (char)('0' + frac);
        out[4] = ' ';
        out[5] = 'M';
        out[6] = 'B';
        out[7] = 0;
    } else if (bytes >= 1024) {
        u32 whole = bytes / 1024u;
        u32 frac = (bytes / 102u) % 10u;
        out[0] = (char)('0' + (whole / 100) % 10);
        out[1] = (char)('0' + (whole / 10) % 10);
        out[2] = (char)('0' + whole % 10);
        out[3] = '.';
        out[4] = (char)('0' + frac);
        out[5] = ' ';
        out[6] = 'K';
        out[7] = 'B';
        out[8] = 0;
    } else {
        u32 v = bytes;
        char tmp[12];
        int n = 0;
        if (v == 0) tmp[n++] = '0';
        while (v) {
            tmp[n++] = (char)('0' + v % 10);
            v /= 10;
        }
        int k = 0;
        while (n) out[k++] = tmp[--n];
        out[k++] = ' ';
        out[k++] = 'B';
        out[k] = 0;
    }
}

static void app_files_body(int x, int y, int w, int h);

/* ------------------------------------------------------------------------- */
/*  App: Files (RVFS browser)                                                 */
/* ------------------------------------------------------------------------- */
#define FS_MAX_ENTRIES 32
static char fs_path[160] = "/";
static RvfsEntry fs_entries[FS_MAX_ENTRIES];
static int fs_entry_count;
static int fs_selected = -1;
static char fs_preview[1200];
static int fs_preview_len;
static int fs_preview_kind;      /* 0 text, 1 RVEX, 2 RVLB */
static char fs_preview_name[72];
static int fs_ready;
static u64 fs_last_click;
static int fs_last_click_index = -1;

static int has_ext(const char *name, const char *ext)
{
    int n = (int)strlen(name);
    int m = (int)strlen(ext);
    if (n <= m + 1 || name[n - m - 1] != '.')
        return 0;
    for (int i = 0; i < m; i++) {
        char a = name[n - m + i];
        char b = ext[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void preview_text(const char *text)
{
    int n = 0;
    while (text[n] && n < (int)sizeof(fs_preview) - 1) {
        fs_preview[n] = text[n];
        n++;
    }
    fs_preview[n] = 0;
    fs_preview_len = n;
}

static int installed_marker(void)
{
    RvfsStat st;
    return rvfs_mounted() && rvfs_stat("/System/installed", &st) == RVFS_OK;
}

static int dir_first_cmp(const RvfsEntry *a, const RvfsEntry *b)
{
    if (a->type != b->type)
        return a->type == 2 ? -1 : 1;
    return strcmp(a->name, b->name);
}

static void files_refresh(void)
{
    fs_entry_count = 0;
    fs_selected = -1;
    fs_preview_len = 0;
    fs_preview_kind = 0;
    fs_preview_name[0] = 0;
    fs_ready = rvfs_mounted();
    if (!fs_ready)
        return;

    for (int i = 0; i < FS_MAX_ENTRIES; i++) {
        RvfsEntry e;
        if (rvfs_readdir(fs_path, (u32)i, &e) <= 0)
            break;
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        fs_entries[fs_entry_count++] = e;
    }

    for (int i = 1; i < fs_entry_count; i++) {
        RvfsEntry key = fs_entries[i];
        int j = i - 1;
        while (j >= 0 && dir_first_cmp(&fs_entries[j], &key) > 0) {
            fs_entries[j + 1] = fs_entries[j];
            j--;
        }
        fs_entries[j + 1] = key;
    }
}

static void files_enter(const char *name)
{
    char next[160];
    path_join(next, fs_path, name);
    if (strlen(next) >= sizeof(fs_path) - 1)
        return;
    path_copy(fs_path, next, sizeof(fs_path));
    files_refresh();
}

static void files_up(void)
{
    if (strcmp(fs_path, "/") == 0)
        return;
    int n = (int)strlen(fs_path);
    while (n > 1 && fs_path[n - 1] != '/')
        n--;
    if (n > 1)
        n--;
    fs_path[n] = 0;
    files_refresh();
}

static void pkg_add(char *buf, int *n, int max, const char *s)
{
    while (*s && *n < max - 1)
        buf[(*n)++] = *s++;
    buf[*n] = 0;
}

static void pkg_add_num(char *buf, int *n, int max, u32 v)
{
    char digits[12];
    int k = 0;
    if (v == 0)
        digits[k++] = '0';
    while (v) {
        digits[k++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (k > 0 && *n < max - 1)
        buf[(*n)++] = digits[--k];
    buf[*n] = 0;
}

static void pkg_describe(const char *path, char *out, int max)
{
    RvpkgInfo info;
    int n = 0;
    out[0] = 0;

    int rc = rvpkg_info(path, &info);
    if (rc) {
        pkg_add(out, &n, max, "This is not a valid package.\n\n");
        pkg_add(out, &n, max, rvpkg_strerror(rc));
        return;
    }

    pkg_add(out, &n, max, "Package: ");
    pkg_add(out, &n, max, info.name);
    pkg_add(out, &n, max, "\nVersion: ");
    pkg_add(out, &n, max, info.version);
    if (info.author[0]) {
        pkg_add(out, &n, max, "\nAuthor: ");
        pkg_add(out, &n, max, info.author);
    }
    pkg_add(out, &n, max, "\n");
    pkg_add_num(out, &n, max, info.count);
    pkg_add(out, &n, max, " entries, ");
    char sz[12];
    fmt_size(sz, info.total_bytes);
    pkg_add(out, &n, max, sz);
    pkg_add(out, &n, max, "\n\nThe files install to the paths in the\n"
            "package, with folders created as needed.\n\n"
            "Double-click (or press Install) to sideload.");
}

static void pkg_install(const char *path, const char *name)
{
    if (!rvfs_mounted()) {
        notif_push("A volume is needed to install packages", C_RED);
        return;
    }

    RvpkgResult res;
    int rc = rvpkg_install(path, &res);

    char note[76];
    int n = 0;
    if (rc == RVPKG_OK) {
        pkg_add(note, &n, sizeof(note), "Installed ");
        pkg_add(note, &n, sizeof(note), res.name[0] ? res.name : name);
        pkg_add(note, &n, sizeof(note), " (");
        pkg_add_num(note, &n, sizeof(note), res.files);
        pkg_add(note, &n, sizeof(note), " files)");
        files_refresh();
    } else {
        pkg_add(note, &n, sizeof(note), "Package failed - ");
        pkg_add(note, &n, sizeof(note), rvpkg_strerror(rc));
    }
    notif_push(note, rc == RVPKG_OK ? C_GREEN : C_RED);
}

static void files_preview(int index)
{
    fs_selected = index;
    fs_preview_len = 0;
    fs_preview_name[0] = 0;
    if (index < 0 || index >= fs_entry_count)
        return;
    RvfsEntry *e = &fs_entries[index];
    if (e->type != 1)
        return;

    path_copy(fs_preview_name, e->name, sizeof(fs_preview_name));

    char path[192];
    path_join(path, fs_path, e->name);

    if (has_ext(e->name, "rvpkg")) {
        fs_preview_kind = 3;
        pkg_describe(path, fs_preview, sizeof(fs_preview));
        fs_preview_len = (int)strlen(fs_preview);
        return;
    }

    if (has_ext(e->name, "rvx") || has_ext(e->name, "lib")) {
        int exe = has_ext(e->name, "rvx");
        fs_preview_kind = exe ? 1 : 2;
        char info[400];
        int n = 0;
        const char *head = exe
            ? "RVEX executable\n\nEntry point, image size, stack size and\n"
              "named imports.\n\nDouble-click this file to load and run it.\n"
              "The kernel rebases the image, resolves imports\n"
              "against its API and /System/Libs, then calls\n"
              "_start on a private stack.\n\n"
            : "RVLB relocatable library\n\nFlat image linked at address 0\n"
              "with named exports. Libraries in /System/Libs\n"
              "are loaded automatically before an executable\n"
              "runs, so any .rvx can import their symbols.\n\n";
        while (head[n] && n < (int)sizeof(info) - 1) {
            info[n] = head[n];
            n++;
        }
        info[n] = 0;
        preview_text(info);
        return;
    }

    fs_preview_kind = 0;
    int n = rvfs_read(path, 0, fs_preview, sizeof(fs_preview) - 1);
    if (n < 0)
        n = 0;
    fs_preview_len = n;
    fs_preview[n] = 0;
}

/* A launched program is a process now.  This is called once its process has
   gone: the console stops following it and the notification says how it
   ended.  A kill counts as a failure. */
static void module_finished(int pid, const char *title)
{
    int code = rvmod_exit_code_of(pid);
    console_source = 1;

    char note[80];
    int n = 0;
    const char *prefix = code == 0 ? "Ran " : "Program failed - ";
    while (*prefix && n < 79) note[n++] = *prefix++;
    for (int i = 0; title[i] && n < 79; i++) note[n++] = title[i];
    note[n] = 0;
    notif_push(note, code == 0 ? C_GREEN : C_RED);
}

/* Called every frame: notices when the program the console follows exits or
   is killed from the task manager. */
static void module_poll(void)
{
    for (int i = 0; i < FOLLOW_MAX; i++) {
        if (!follow_pids[i])
            continue;
        if (proc_find(follow_pids[i]) >= 0)
            continue;
        int pid = follow_pids[i];
        char title[40];
        path_copy(title, follow_titles[i], sizeof(title));
        follow_pids[i] = 0;
        follow_titles[i][0] = 0;
        if (module_pid == pid)
            module_pid = 0;
        module_finished(pid, title);
    }
}

static void ui_launch_module(const char *path, const char *label)
{
    if (ui_busy)
        return;                 /* the click landed inside a pump */

    serial_write("ui: launching ");
    serial_write(path);
    serial_write("\r\n");

    /* Show the output window while the loader works, so its messages and the
       program's own output appear as they happen.  A program that opens a
       window of its own replaces it; see module_sync(). */
    const char *title = (label && label[0]) ? label : path;
    path_copy(console_title, title, sizeof(console_title));
    path_copy(wins[APP_CONSOLE].title, title,
              sizeof(wins[APP_CONSOLE].title));
    console_source = 1;
    if (wins[APP_CONSOLE].open) {
        wins[APP_CONSOLE].minimized = 0;
        wins[APP_CONSOLE].open_time = ui_now;
        focus_app(APP_CONSOLE);
    } else {
        toggle_app(APP_CONSOLE);
    }
    ui_pump();

    int pid = rvmod_run(path);
    if (pid > 0) {
        /* The console shows this process; module_poll() notices its end. */
        module_pid = pid;
        follow_add(pid, title);
        return;
    }

    console_source = 0;
    char note[80];
    int n = 0;
    const char *prefix = "Program failed - ";
    while (*prefix && n < 79) note[n++] = *prefix++;
    for (int i = 0; title[i] && n < 79; i++) note[n++] = title[i];
    note[n] = 0;
    notif_push(note, C_RED);
}

static void files_launch(int index)
{
    if (index < 0 || index >= fs_entry_count)
        return;
    if (ui_busy)
        return;                 /* a load is still running */
    RvfsEntry *e = &fs_entries[index];

    char path[192];
    path_join(path, fs_path, e->name);

    if (has_ext(e->name, "rvpkg")) {
        serial_write("ui: installing ");
        serial_write(path);
        serial_write("\r\n");
        pkg_install(path, e->name);
        return;
    }

    ui_launch_module(path, e->name);
}

static int app_files_click(int x, int y, int w, int h, int mx, int my)
{
    if (!fs_ready)
        return 1;
    if (point_in(x, y + S(6), S(28), S(28), mx, my)) {
        files_up();
        return 1;
    }

    int listw = w * 55 / 100;
    int ry = y + S(52);
    int rh = S(38);
    int maxrows = (h - S(78)) / rh;
    if (maxrows < 1) maxrows = 1;
    for (int i = 0; i < fs_entry_count && i < maxrows; i++) {
        int yy = ry + i * rh;
        if (mx >= x && mx < x + listw && my >= yy && my < yy + rh) {
            if (fs_entries[i].type == 2) {
                fs_last_click_index = -1;
                files_enter(fs_entries[i].name);
            } else if (has_ext(fs_entries[i].name, "rvx") ||
                       has_ext(fs_entries[i].name, "rvpkg")) {
                u64 now = timer_ms();
                if (fs_last_click_index == i && now - fs_last_click < 600) {
                    fs_last_click_index = -1;
                    files_launch(i);
                } else {
                    files_preview(i);
                    fs_last_click_index = i;
                    fs_last_click = now;
                }
            } else {
                fs_last_click_index = -1;
                files_preview(i);
            }
            return 1;
        }
    }
    return 1;
}

static void app_files_body(int x, int y, int w, int h)
{
    if (!fs_ready) {
        text_at(&g_font_title19, x + S(4), y + S(40), "No volume", C_INK, 240);
        text_at(&g_font_ui13, x + S(4), y + S(62),
                "An RVFS volume was not found on any ATA disk.", C_MUTED, 220);
        return;
    }

    const RvfsVolume *vol = rvfs_volume();

    /* toolbar */
    int us = S(28);
    gfx_fill_round(x, y + S(6), us, us, S(9), 0xFFFFFF, 190);
    line(x + S(9), y + S(22), x + us / 2, y + S(16), C_INK, 235);
    line(x + us / 2, y + S(16), x + us - S(9), y + S(22), C_INK, 235);

    text_tracked(&g_font_ui13, x + S(38), y + S(26), "RVFS", 0x8A94AE, 230, 2);
    int px = x + S(38) + tw(&g_font_ui13, "RVFS") + S(10);
    text_fit(&g_font_ui13, px, y + S(26), fs_path, w - (px - x) - S(120),
             C_INK, 245);

    if (vol) {
        char info[32];
        u32 free_mb = vol->free_blocks * vol->block_size / (1024u * 1024u);
        u32 k = 0;
        const char *p = "free ";
        while (*p) info[k++] = *p++;
        char num[12];
        int n = 0;
        if (free_mb == 0) num[n++] = '0';
        while (free_mb) { num[n++] = (char)('0' + free_mb % 10); free_mb /= 10; }
        while (n) info[k++] = num[--n];
        info[k++] = ' '; info[k++] = 'M'; info[k++] = 'B'; info[k] = 0;
        text_at(&g_font_ui13, x + w - tw(&g_font_ui13, info),
                y + S(26), info, C_MUTED, 220);
    }

    gfx_fill_rect(x, y + S(42), w, 1, C_LINE);

    int listw = w * 55 / 100;
    int ry = y + S(52);
    int rh = S(38);
    int maxrows = (h - S(78)) / rh;
    if (maxrows < 1) maxrows = 1;

    for (int i = 0; i < fs_entry_count && i < maxrows; i++) {
        int yy = ry + i * rh;
        RvfsEntry *e = &fs_entries[i];
        if (i == fs_selected)
            gfx_fill_round(x - S(2), yy - S(2), listw, rh - S(2), S(9),
                           0xE8F0FE, 240);
        if (e->type == 2)
            folder_tile(x + S(4), yy + S(5), S(24), C_ACCENT);
        else
            doc_tile(x + S(4), yy + S(5), S(24));

        text_fit(&g_font_ui13, x + S(38), yy + S(20), e->name,
                 listw - S(66), C_INK, 245);
        if (e->type == 1) {
            char sz[12];
            fmt_size(sz, e->size);
            text_at(&g_font_ui13, x + listw - tw(&g_font_ui13, sz) - S(4),
                    yy + S(20), sz, 0x93A0B8, 210);
        }
    }

    if (fs_entry_count == 0)
        text_at(&g_font_ui13, x + S(6), ry + S(20), "Empty folder",
                C_MUTED, 180);

    /* preview pane */
    int pvx = x + listw + S(8);
    int pvw = w - listw - S(8);
    gfx_panel(pvx, y + S(50), pvw, h - S(76), S(12), 0xFFFFFF, 150,
              0xDCE4F2, 190);

    if (fs_selected >= 0 && fs_selected < fs_entry_count) {
        RvfsEntry *e = &fs_entries[fs_selected];
        text_tracked(&g_font_ui13, pvx + S(12), y + S(70),
                     e->type == 2 ? "FOLDER" : "PREVIEW", 0x8A94AE, 225, 2);
        text_fit(&g_font_ui15sb, pvx + S(12), y + S(92), e->name,
                 pvw - S(24), C_INK, 245);
        if (e->type == 2) {
            char sub[40];
            path_copy(sub, "Open to browse this folder.", 39);
            text_at(&g_font_ui13, pvx + S(12), y + S(112), sub, C_MUTED, 210);
        } else if (fs_preview_len > 0) {
            if (fs_preview_kind) {
                const char *tag = fs_preview_kind == 1 ? "RVEX" :
                                  fs_preview_kind == 2 ? "RVLB" : "RVPKG";
                u32 tagbg = fs_preview_kind == 1 ? 0xE7F0FF :
                            fs_preview_kind == 2 ? 0xE6FAF9 : 0xEFE8FF;
                u32 tagfg = fs_preview_kind == 1 ? C_ACCENT :
                            fs_preview_kind == 2 ? 0x0E9C9E : 0x6B3FD4;
                int tagw = tw(&g_font_ui13, tag) + S(16);
                gfx_panel(pvx + S(12), y + S(104), tagw, S(20), S(5),
                          tagbg, 255, tagfg, 200);
                text_center(&g_font_ui13, pvx + S(12) + tagw / 2,
                            y + S(118), tag, tagfg, 245);
            }
            draw_wrapped(&g_font_ui13, pvx + S(12), y + S(140), pvw - S(24),
                         fs_preview, 0x4A5670, 230, S(17),
                         imax(1, (h - S(174)) / S(17)));
        } else {
            text_at(&g_font_ui13, pvx + S(12), y + S(112),
                    "Empty file", C_MUTED, 200);
        }
    } else {
        text_at(&g_font_ui13, pvx + S(12), y + S(70),
                "Select a file to preview it.", C_MUTED, 200);
    }

    char foot[48];
    u32 n = 0;
    char num[8];
    int k = 0, v = fs_entry_count;
    if (v == 0) num[k++] = '0';
    while (v) { num[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) foot[n++] = num[--k];
    const char *items = " items";
    while (*items) foot[n++] = *items++;
    if (vol) {
        const char *tail = "  ·  RVFS";
        while (*tail) foot[n++] = *tail++;
    }
    foot[n] = 0;
    text_at(&g_font_ui13, x + S(2), y + h - S(4), foot, C_MUTED, 180);
}

/* ------------------------------------------------------------------------- */
/*  App: Downloads                                                            */
/* ------------------------------------------------------------------------- */
#define DL_MAX        48
#define DL_IMG_PX     (256 * 256)
#define DL_FILE_MAX   (96 * 1024)

static DlEntry dl_entries[DL_MAX];
static int dl_count;
static int dl_selected = -1;
static int dl_ready;
static char dl_preview[1000];
static int dl_preview_len;
static Img dl_image;
static int dl_image_ok;
static int dl_image_fail;   /* an image, but too big for the preview buffer */
static u8 dl_filebuf[DL_FILE_MAX];
static u32 dl_image_px[DL_IMG_PX];
static u64 dl_last_click;
static int dl_last_click_index = -1;

static void dl_refresh(void)
{
    dl_count = dl_list(dl_entries, DL_MAX);
    dl_ready = rvfs_mounted();
    if (dl_selected >= dl_count)
        dl_selected = dl_count - 1;
    /* Show something as soon as the app opens, rather than an empty pane. */
    if (dl_selected < 0 && dl_count > 0)
        dl_selected = 0;
    dl_preview_len = 0;
    dl_image_ok = 0;
    dl_image_fail = 0;
    dl_last_click_index = -1;
}

static int dl_is_image(const char *name)
{
    return has_ext(name, "png") || has_ext(name, "jpg") ||
           has_ext(name, "jpeg") || has_ext(name, "gif") ||
           has_ext(name, "bmp") || has_ext(name, "webp") ||
           has_ext(name, "svg");
}

static void dl_path(int index, char *path, int max)
{
    int n = 0;
    const char *dir = DL_DIR "/";
    while (dir[n] && n < max - 1) { path[n] = dir[n]; n++; }
    for (int i = 0; dl_entries[index].name[i] && n < max - 1; i++)
        path[n++] = dl_entries[index].name[i];
    path[n] = 0;
}

static void dl_install(int index)
{
    if (index < 0 || index >= dl_count)
        return;
    char path[192];
    dl_path(index, path, sizeof(path));
    pkg_install(path, dl_entries[index].name);
}

static void dl_open(int index)
{
    if (index < 0 || index >= dl_count)
        return;
    char path[192];
    dl_path(index, path, sizeof(path));

    dl_preview_len = 0;
    dl_image_ok = 0;
    dl_image_fail = 0;

    if (has_ext(dl_entries[index].name, "rvpkg")) {
        pkg_describe(path, dl_preview, sizeof(dl_preview));
        dl_preview_len = (int)strlen(dl_preview);
        return;
    }

    if (has_ext(dl_entries[index].name, "rvx")) {
        ui_launch_module(path, dl_entries[index].name);
        return;
    }

    int r = rvfs_read(path, 0, dl_filebuf, sizeof(dl_filebuf));
    if (r <= 0) {
        dl_preview_len = 0;
        return;
    }

    if (dl_is_image(dl_entries[index].name)) {
        if (img_decode(dl_filebuf, r, dl_image_px, DL_IMG_PX, &dl_image))
            dl_image_ok = 1;
        else
            dl_image_fail = 1;
        return;
    }

    int k = r < (int)sizeof(dl_preview) - 1 ? r : (int)sizeof(dl_preview) - 1;
    memcpy(dl_preview, dl_filebuf, (size_t)k);
    dl_preview[k] = 0;
    for (int i = 0; i < k; i++)
        if (dl_preview[i] == '\r' || dl_preview[i] == '\t')
            dl_preview[i] = ' ';
    dl_preview_len = k;
}

static int app_downloads_click(int x, int y, int w, int h, int mx, int my)
{
    if (!dl_ready)
        return 1;
    if (dl_dirty) {
        dl_refresh();
        dl_dirty = 0;
    }

    int listw = w * 52 / 100;
    int ry = y + S(52);
    int rh = S(38);
    int maxrows = (h - S(78)) / rh;
    if (maxrows < 1) maxrows = 1;
    for (int i = 0; i < dl_count && i < maxrows; i++) {
        int yy = ry + i * rh;
        if (mx >= x && mx < x + listw && my >= yy && my < yy + rh) {
            if (has_ext(dl_entries[i].name, "rvpkg")) {
                u64 now = timer_ms();
                if (dl_last_click_index == i && now - dl_last_click < 600) {
                    dl_last_click_index = -1;
                    dl_install(i);
                } else {
                    dl_last_click_index = i;
                    dl_last_click = now;
                    dl_selected = i;
                    dl_open(i);
                }
                return 1;
            }
            dl_last_click_index = -1;
            dl_selected = i;
            dl_open(i);
            return 1;
        }
    }

    /* The selection menu: three buttons under the preview pane. */
    int pvx = x + listw + S(8);
    int pvw = w - listw - S(8);
    int by = y + h - S(96);
    if (dl_selected >= 0 && dl_selected < dl_count &&
        mx >= pvx + S(12) && mx < pvx + pvw - S(12)) {
        if (my >= by && my < by + S(24)) {
            if (has_ext(dl_entries[dl_selected].name, "rvpkg"))
                dl_install(dl_selected);
            else
                dl_open(dl_selected);
            return 1;
        }
        if (my >= by + S(30) && my < by + S(54)) {
            int r = dl_copy_to(dl_entries[dl_selected].name, "/");
            notif_push(r > 0 ? "Copied to /" : "Copy failed",
                       r > 0 ? C_GREEN : C_RED);
            return 1;
        }
        if (my >= by + S(60) && my < by + S(84)) {
            dl_delete(dl_entries[dl_selected].name);
            notif_push("Deleted", C_TEAL);
            dl_refresh();
            return 1;
        }
    }
    return 1;
}

static void dl_button(int x, int y, int w, const char *label, u32 fg,
                      u32 bg)
{
    GuiStyle style;
    GuiState st = { point_in(x, y, w, S(24), mouse_x, mouse_y), 0, 0, 1, 0 };
    GuiRect r = { x, y, w, S(24) };

    gui_style_secondary(&style);
    style.radius = S(7);
    style.fill = bg;
    style.fill_hot = bg;
    style.ink = fg;
    gui_button(r, label, &st, &style);
}

static void app_downloads_body(int x, int y, int w, int h)
{
    if (dl_dirty) {
        int had = dl_selected;
        dl_refresh();
        dl_dirty = 0;
        if (dl_selected != had)
            dl_open(dl_selected);
    }

    text_at(&g_font_title19, x + S(4), y + S(24), "Downloads", C_INK, 245);

    char sub[64];
    int n = 0;
    const char *d = "/Downloads";
    while (d[n]) { sub[n] = d[n]; n++; }
    const char *sep = "  ·  ";
    while (*sep) sub[n++] = *sep++;
    if (dl_count == 0) sub[n++] = '0';
    else {
        char num[8];
        int k = 0, v = dl_count;
        while (v) { num[k++] = (char)('0' + v % 10); v /= 10; }
        while (k) sub[n++] = num[--k];
    }
    const char *tail = " files";
    while (*tail) sub[n++] = *tail++;
    sub[n] = 0;
    text_at(&g_font_ui13, x + S(4), y + S(42), sub, C_MUTED, 215);

    if (!dl_ready) {
        text_at(&g_font_ui13, x + S(4), y + S(72),
                "An RVFS volume is needed to keep downloads.",
                C_MUTED, 215);
        return;
    }

    int listw = w * 52 / 100;
    int ry = y + S(52);
    int rh = S(38);
    int maxrows = (h - S(78)) / rh;
    if (maxrows < 1) maxrows = 1;

    for (int i = 0; i < dl_count && i < maxrows; i++) {
        int yy = ry + i * rh;
        DlEntry *e = &dl_entries[i];
        if (i == dl_selected)
            gfx_fill_round(x - S(2), yy - S(2), listw, rh - S(2), S(9),
                           0xE8F0FE, 240);
        doc_tile(x + S(4), yy + S(5), S(24));
        text_fit(&g_font_ui13, x + S(38), yy + S(20), e->name,
                 listw - S(70), C_INK, 245);
        char sz[12];
        fmt_size(sz, e->size);
        text_at(&g_font_ui13, x + listw - tw(&g_font_ui13, sz) - S(4),
                yy + S(20), sz, 0x93A0B8, 210);
    }

    if (dl_count == 0)
        text_at(&g_font_ui13, x + S(6), ry + S(20),
                "Nothing downloaded yet", C_MUTED, 180);

    /* preview + the file menu */
    int pvx = x + listw + S(8);
    int pvw = w - listw - S(8);
    int pvh = h - S(110);
    gfx_panel(pvx, y + S(50), pvw, pvh, S(12), 0xFFFFFF, 150,
              0xDCE4F2, 190);

    if (dl_selected >= 0 && dl_selected < dl_count) {
        DlEntry *e = &dl_entries[dl_selected];
        text_tracked(&g_font_ui13, pvx + S(12), y + S(70), "PREVIEW",
                     0x8A94AE, 225, 2);
        text_fit(&g_font_ui15sb, pvx + S(12), y + S(92), e->name,
                 pvw - S(24), C_INK, 245);

        if (dl_image_ok && dl_image.w > 0 && dl_image.h > 0) {
            RvImage rv;
            rv.width = (u32)dl_image.w;
            rv.height = (u32)dl_image.h;
            rv.pixels = dl_image.px;
            int iw = dl_image.w, ih = dl_image.h;
            int avail_w = pvw - S(24);
            int avail_h = pvh - S(64);
            if (iw > avail_w) {
                ih = ih * avail_w / iw;
                iw = avail_w;
            }
            if (ih > avail_h) {
                iw = iw * avail_h / ih;
                ih = avail_h;
            }
            if (iw > 0 && ih > 0)
                gfx_blit_scaled(&rv, pvx + S(12), y + S(104), iw, ih);
        } else if (dl_image_fail) {
            text_at(&g_font_ui13, pvx + S(12), y + S(112),
                    "This image is too large to preview here.", C_MUTED, 200);
            text_at(&g_font_ui13, pvx + S(12), y + S(132),
                    "Open it in the browser or copy it to /.", C_MUTED, 200);
        } else if (dl_preview_len > 0) {
            draw_wrapped(&g_font_ui13, pvx + S(12), y + S(112),
                         pvw - S(24), dl_preview, 0x4A5670, 230, S(17),
                         imax(1, (pvh - S(70)) / S(17)));
        } else {
            text_at(&g_font_ui13, pvx + S(12), y + S(112),
                    "Click a file to open it", C_MUTED, 200);
        }

        int by = y + h - S(96);
        int bw = pvw - S(24);
        const char *open_label = has_ext(e->name, "rvpkg") ? "Install"
                                                             : "Open";
        dl_button(pvx + S(12), by, bw, open_label, 0xFFFFFF, C_ACCENT);
        dl_button(pvx + S(12), by + S(30), bw, "Copy to /", C_INK, 0xE8F0FE);
        dl_button(pvx + S(12), by + S(60), bw, "Delete", 0xFFFFFF, C_RED);
    } else {
        text_at(&g_font_ui13, pvx + S(12), y + S(72),
                "Select a file to preview it.", C_MUTED, 200);
    }

    text_at(&g_font_ui13, x + S(2), y + h - S(4),
            "Downloads arrive here from the browser", C_MUTED, 175);
}

/* ------------------------------------------------------------------------- */
/*  App: Settings                                                             */
/* ------------------------------------------------------------------------- */
static void settings_section(int x, int y, const char *label)
{
    text_tracked(&g_font_ui13, x, y, label, 0x8A94AE, 220, 2);
}

static int wifi_selected;
static char wifi_pass[64];
static char wifi_note[80] = "Select a network, then press Connect.";
static int wifi_focus;

static void settings_note(const char *text)
{
    path_copy(wifi_note, text, sizeof(wifi_note));
}

static void settings_connect(void)
{
    const WifiApInfo *ap = wifi_ap(wifi_selected);
    if (!ap) {
        settings_note("No network selected");
        return;
    }
    char err[80];
    int r = wifi_connect(wifi_selected, wifi_pass, err, sizeof(err));
    if (r == 0) {
        settings_note(wifi_status());
        wifi_focus = 0;
        if (window_visible(APP_BROWSER) &&
            strcmp(browser_url, "about:wifi") == 0)
            browser_navigate(browser_url, wins[APP_BROWSER].w - S(28), 0);
    } else {
        settings_note(err[0] ? err : "Connection failed");
    }
}

/* The network list is the in-kernel demo table, so it is never described as
   a scan.  When a real card was found the panel gives it a header block and
   there is room for two demo rows instead of five. */
/* The radio block costs three lines, so the list shrinks to fit under it. */
static int settings_radio_block(void)
{
    return wifi_list_is_demo() && wifi_radio_present();
}

static int settings_rows_y(int y)
{
    return y + (settings_radio_block() ? S(207) : S(144));
}

static int settings_row_count(void)
{
    int count = wifi_ap_count();
    int max = settings_radio_block() ? 2 : 5;
    return count > max ? max : count;
}

static int settings_ap_hit(int x, int y, int w, int mx, int my)
{
    int rows_y = settings_rows_y(y);
    int rh = S(22);
    int count = settings_row_count();
    for (int i = 0; i < count; i++) {
        int yy = rows_y + i * rh;
        if (mx >= x && mx < x + w - S(8) && my >= yy && my < yy + rh)
            return i;
    }
    return -1;
}

static int app_settings_click(int x, int y, int w, int h, int mx, int my)
{
    int right = x + w - S(6);
    int sw_w = S(38);

    if (mx >= right - sw_w && mx < right && my >= y + S(78) &&
        my < y + S(98)) {
        if (wifi_connected())
            wifi_disconnect(), settings_note("Wi-Fi disconnected");
        else
            settings_connect();
        return 1;
    }

    int ap = settings_ap_hit(x, y, w, mx, my);
    if (ap >= 0) {
        if (ap != wifi_selected) {
            wifi_selected = ap;
            wifi_pass[0] = 0;
            const WifiApInfo *info = wifi_ap(ap);
            if (info && info->security == 0)
                settings_note("Open network: press Connect");
            else
                settings_note("Enter the WPA2 passphrase");
        }
        return 1;
    }

    const WifiApInfo *sel = wifi_ap(wifi_selected);
    if (sel && sel->security &&
        mx >= x + S(4) && mx < x + w - S(8) &&
        my >= y + S(258) && my < y + S(284)) {
        wifi_focus = 1;
        return 1;
    }

    if (my >= y + S(288) && my < y + S(316)) {
        if (mx >= x + S(4) && mx < x + S(100)) {
            wifi_focus = 0;
            settings_connect();
            return 1;
        }
        if (mx >= x + S(108) && mx < x + S(212)) {
            wifi_disconnect();
            settings_note("Wi-Fi disconnected");
            return 1;
        }
        if (mx >= x + w - S(126) && mx < x + w - S(4)) {
            if (window_visible(APP_BROWSER)) {
                browser_focus_url = 0;
                browser_navigate("http://revertical.local/",
                                 wins[APP_BROWSER].w - S(28), 1);
                focus_app(APP_BROWSER);
            } else {
                toggle_app(APP_BROWSER);
                browser_navigate("http://revertical.local/",
                                 wins[APP_BROWSER].w - S(28), 1);
            }
            return 1;
        }
    }

    (void)h;
    return 1;
}

static void draw_lock(int x, int y, u32 color)
{
    gfx_fill_round(x - S(4), y - S(1), S(8), S(6), S(2), color, 230);
    gfx_fill_round(x - S(3), y - S(6), S(6), S(7), S(3), color, 90);
    gfx_fill_circle(x, y + S(2), S(1), 0xFFFFFF, 200);
}

static void app_settings_body(int x, int y, int w, int h)
{
    int right = x + w - S(6);
    int sw_w = S(38);
    NetIf *eth = net_wired();
    int eth_up = eth && eth->up && eth->ip;

    const char *eth_note;
    u32 eth_dot;
    if (!eth) {
        eth_note = "No adapter found";
        eth_dot = 0xB9C5DA;
    } else if (!eth->link) {
        eth_note = "No carrier - check the cable";
        eth_dot = 0xE8A33D;
    } else if (!eth->ip) {
        eth_note = "Carrier up, waiting for DHCP";
        eth_dot = 0xE8A33D;
    } else {
        eth_note = net_ip_text(eth->ip);
        eth_dot = C_GREEN;
    }

    settings_section(x + S(4), y + S(14), "CONNECTIVITY");

    gfx_fill_circle(x + S(12), y + S(36), S(5), eth_dot, 255);
    text_at(&g_font_ui15sb, x + S(24), y + S(41), "Ethernet", C_INK, 245);
    text_fit(&g_font_ui13, x + S(24), y + S(57), eth_note,
             w - S(100), eth_up ? 0x58658A : C_MUTED, 215);
    if (eth_up)
        text_at(&g_font_ui13, right - tw(&g_font_ui13, "DHCP"),
                y + S(41), "DHCP", C_GREEN, 225);

    gfx_fill_rect(x + S(4), y + S(66), w - S(8), 1, C_LINE);

    text_at(&g_font_ui15sb, x + S(4), y + S(92), "Wi-Fi", C_INK, 245);
    text_at(&g_font_ui13, x + S(4), y + S(108),
            wifi_connected() ? wifi_status() : "Not connected",
            wifi_connected() ? C_GREEN : C_MUTED, 220);
    draw_switch(right - sw_w, y + S(78), wifi_connected());

    gfx_fill_rect(x + S(4), y + S(118), w - S(8), 1, C_LINE);

    if (settings_radio_block()) {
        /* There is no 802.11 driver, so the card cannot enumerate the
           networks around the machine.  Naming the detected radio and
           saying so is honest; listing demo SSIDs under "available
           networks" was not. */
        settings_section(x + S(4), y + S(134), "WI-FI RADIO");
        text_at(&g_font_ui13, right - tw(&g_font_ui13, wifi_radio_id()),
                y + S(137), wifi_radio_id(), C_MUTED, 205);
        text_fit(&g_font_ui15sb, x + S(4), y + S(155), wifi_radio_name(),
                 w - S(8), C_INK, 245);
        text_fit(&g_font_ui13, x + S(4), y + S(173),
                 "No 802.11 driver is built in, so this card cannot scan.",
                 w - S(8), 0x8A94AE, 215);
        gfx_fill_rect(x + S(4), y + S(189), w - S(8), 1, C_LINE);
        settings_section(x + S(4), y + S(197), "DEMO NETWORK");
    } else if (wifi_list_is_demo()) {
        /* No card at all: the demo table is all there is, and the short
           header leaves room for every entry. */
        settings_section(x + S(4), y + S(134), "DEMO NETWORK");
        text_at(&g_font_ui13, right - tw(&g_font_ui13, "no radio"),
                y + S(137), "no radio", C_MUTED, 205);
    } else {
        settings_section(x + S(4), y + S(134), "AVAILABLE NETWORKS");
    }

    int rows_y = settings_rows_y(y);
    int rh = S(22);
    int count = settings_row_count();
    for (int i = 0; i < count; i++) {
        const WifiApInfo *ap = wifi_ap(i);
        int yy = rows_y + i * rh;
        if (i == wifi_selected)
            gfx_fill_round(x + S(2), yy - S(1), w - S(6), rh - S(2),
                           S(7), 0xE8F0FE, 245);
        if (ap->security)
            draw_lock(x + S(14), yy + S(11), C_INK);
        else
            gfx_fill_circle(x + S(14), yy + S(11), S(4), 0x9FB0CC, 160);
        text_fit(&g_font_ui13, x + S(28), yy + S(15), ap->ssid,
                 w - S(150), C_INK, 245);

        char meta[48];
        int n = 0;
        const char *sec = ap->security ? "WPA2" : "Open";
        while (*sec) meta[n++] = *sec++;
        meta[n++] = ' ';
        meta[n++] = ' ';
        if (ap->rssi < 0) meta[n++] = '-';
        int rssi = ap->rssi < 0 ? -ap->rssi : ap->rssi;
        char num[8];
        int k = 0;
        if (rssi == 0) num[k++] = '0';
        while (rssi) { num[k++] = (char)('0' + rssi % 10); rssi /= 10; }
        while (k) meta[n++] = num[--k];
        const char *tail = " dBm";
        while (*tail) meta[n++] = *tail++;
        meta[n] = 0;
        if (i == wifi_selected)
            text_at(&g_font_ui13, right - tw(&g_font_ui13, meta),
                    yy + S(15), meta, C_ACCENT, 235);
        else
            text_at(&g_font_ui13, right - tw(&g_font_ui13, meta),
                    yy + S(15), meta, 0x93A0B8, 205);
    }

    const WifiApInfo *sel = wifi_ap(wifi_selected);
    int py = y + S(258);
    if (sel && sel->security) {
        GuiStyle style;
        GuiState st = { 0, 0, wifi_focus, 1, (int)((ui_now / 500) & 1) };
        GuiRect field = { x + S(4), py, w - S(8), S(26) };
        gui_style_field(&style);
        style.radius = S(8);
        gui_field(field, wifi_pass, "WPA2 passphrase", 0, &st, &style);
        if (wifi_focus)
            gfx_fill_circle(x + w - S(18), py + S(13), S(4), C_ACCENT, 220);
    } else if (sel) {
        text_at(&g_font_ui13, x + S(6), py + S(18),
                "Open network: no passphrase needed.", C_MUTED, 215);
    }

    int by = y + S(288);
    GuiStyle primary, secondary;
    GuiRect connect = { x + S(4), by, S(96), S(28) };
    GuiRect disconnect = { x + S(108), by, S(104), S(28) };
    GuiRect browser = { x + w - S(126), by, S(122), S(28) };
    gui_style_primary(&primary);
    primary.radius = S(8);
    primary.face = GUI_FONT_UI13;
    primary.shadow = 0;
    gui_style_secondary(&secondary);
    GuiState hot_connect = {
        point_in(connect.x, by, connect.w, S(28), mouse_x, mouse_y),
        0, 0, 1, 0
    };
    GuiState hot_disconnect = {
        point_in(disconnect.x, by, disconnect.w, S(28), mouse_x, mouse_y),
        0, 0, 1, 0
    };
    GuiState hot_browser = {
        point_in(browser.x, by, browser.w, S(28), mouse_x, mouse_y),
        0, 0, 1, 0
    };
    gui_button(connect, "Connect", &hot_connect, &primary);
    gui_button(disconnect, "Disconnect", &hot_disconnect, &secondary);
    secondary.fill = 0xEAF1FFu;
    secondary.fill_hot = 0xDCE8FFu;
    secondary.ink = C_ACCENT;
    gui_button(browser, "Open browser", &hot_browser, &secondary);

    text_fit(&g_font_ui13, x + S(4), y + h - S(6), wifi_note,
             w - S(8), 0x8A94AE, 210);
    (void)h;
}

/* ------------------------------------------------------------------------- */
/*  App: Display                                                              */
/* ------------------------------------------------------------------------- */
static void mode_text(char *out, u32 w, u32 h)
{
    int n = 0, k = 0;
    char tmp[12];
    do { tmp[k++] = (char)('0' + w % 10u); w /= 10u; } while (w);
    while (k) out[n++] = tmp[--k];
    out[n++] = ' ';
    out[n++] = 'x';
    out[n++] = ' ';
    k = 0;
    do { tmp[k++] = (char)('0' + h % 10u); h /= 10u; } while (h);
    while (k) out[n++] = tmp[--k];
    out[n] = 0;
}

#define DISPLAY_ROWS_Y S(86)
#define DISPLAY_ROW_H  S(22)
#define DISPLAY_MAX_ROWS 11

/* Appearance is session state: the picker rewrites the toolkit theme, so
   buttons, switches and the progress bar all follow it. */
static int ui_hue = 220;
static int ui_translucent = 1;

static int display_modes_end(int y)
{
    if (!gfx_can_switch())
        return y + S(64);
    int count = gfx_mode_count();
    int shown = count > DISPLAY_MAX_ROWS ? DISPLAY_MAX_ROWS : count;
    return y + DISPLAY_ROWS_Y + shown * DISPLAY_ROW_H + S(32);
}

static int display_appearance_y(int y)
{
    return display_modes_end(y) + S(34);
}

static GuiRect display_strip_rect(int x, int y, int w)
{
    GuiRect r = { x + S(4), display_appearance_y(y) + S(32), w - S(84),
                  S(14) };
    return r;
}

static GuiRect display_swatch_rect(int x, int y, int w)
{
    GuiRect r = { x + w - S(56), display_appearance_y(y) + S(28), S(36),
                  S(22) };
    return r;
}

static GuiRect display_check_rect(int x, int y)
{
    GuiRect r = { x + S(4), display_appearance_y(y) + S(56), S(18), S(18) };
    return r;
}

static void appearance_apply(void)
{
    GuiTheme t = *gui_theme();
    t.panel_alpha = (u8)(ui_translucent ? 205 : 255);
    gui_theme_set(&t);
}

static void app_display_body(int x, int y, int w, int h)
{
    (void)h;
    int right = x + w - S(6);

    text_at(&g_font_ui13, x + S(4), y + S(14), "ACTIVE MODE", C_MUTED, 215);
    text_at(&g_font_title19, x + S(4), y + S(40), gfx_mode_text(),
            C_INK, 250);
    text_at(&g_font_ui13, right - tw(&g_font_ui13, "firmware"), y + S(40),
            "firmware", C_MUTED, 200);

    if (!gfx_can_switch()) {
        text_at(&g_font_ui13, x + S(4), y + S(64),
                "Switching at runtime needs UEFI firmware.", C_MUTED, 220);
    } else {
        settings_section(x + S(4), y + S(74), "AVAILABLE MODES");

        int count = gfx_mode_count();
        int cur = gfx_mode_current();
        int shown = count > DISPLAY_MAX_ROWS ? DISPLAY_MAX_ROWS : count;
        for (int i = 0; i < shown; i++) {
            u32 mw = 0, mh = 0;
            if (gfx_mode_get(i, &mw, &mh) != 0)
                continue;
            int yy = y + DISPLAY_ROWS_Y + i * DISPLAY_ROW_H;
            if (i == cur)
                gfx_fill_round(x + S(2), yy - S(1), w - S(6),
                               DISPLAY_ROW_H - S(2), S(7), 0xE8F0FE, 245);
            char label[24];
            mode_text(label, mw, mh);
            text_at(&g_font_ui13, x + S(14), yy + S(15), label, C_INK, 245);
            if (i == cur)
                text_at(&g_font_ui13, right - tw(&g_font_ui13, "current"),
                        yy + S(15), "current", C_ACCENT, 235);
        }

        text_fit(&g_font_ui13, x + S(4), y + DISPLAY_ROWS_Y +
                 shown * DISPLAY_ROW_H + S(16),
                 "Click a mode to apply it.  A monitor plugged in at boot is",
                 w - S(8), 0x8A94AE, 210);
        text_fit(&g_font_ui13, x + S(4), y + DISPLAY_ROWS_Y +
                 shown * DISPLAY_ROW_H + S(32),
                 "driven by the firmware; hotplug needs a GPU driver.",
                 w - S(8), 0x8A94AE, 210);
    }

    int ay = display_appearance_y(y);
    settings_section(x + S(4), ay, "APPEARANCE");
    text_at(&g_font_ui13, x + S(4), ay + S(26), "Accent colour",
            C_INK, 240);

    GuiRect strip = display_strip_rect(x, y, w);
    GuiRect swatch = display_swatch_rect(x, y, w);
    gui_hue_bar(strip, ui_hue);
    gui_swatch(swatch, gui_theme()->accent, 1);

    GuiRect box = display_check_rect(x, y);
    int hot = gui_checkbox_hit(box, "Translucent panels", mouse_x, mouse_y);
    gui_checkbox(box, "Translucent panels", ui_translucent, hot, 0);

    text_fit(&g_font_ui13, x + S(4), ay + S(92),
             "The accent repaints buttons, switches and progress bars.",
             w - S(8), 0x8A94AE, 210);
}

static int app_display_click(int x, int y, int w, int h, int mx, int my)
{
    (void)h;
    if (gfx_can_switch()) {
        int count = gfx_mode_count();
        int shown = count > DISPLAY_MAX_ROWS ? DISPLAY_MAX_ROWS : count;
        for (int i = 0; i < shown; i++) {
            int yy = y + DISPLAY_ROWS_Y + i * DISPLAY_ROW_H;
            if (point_in(x + S(2), yy - S(1), w - S(6), DISPLAY_ROW_H,
                         mx, my)) {
                if (gfx_set_mode(i) == 0)
                    ui_display_changed();
                return 1;
            }
        }
    }

    GuiRect strip = display_strip_rect(x, y, w);
    int hue = gui_hue_at(strip, mx, my);
    if (hue >= 0) {
        ui_hue = hue;
        GuiTheme t = *gui_theme();
        t.accent = gui_hue_rgb(hue);
        gui_theme_set(&t);
        return 1;
    }

    GuiRect box = display_check_rect(x, y);
    if (gui_checkbox_hit(box, "Translucent panels", mx, my)) {
        ui_translucent = !ui_translucent;
        appearance_apply();
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  App: Installer                                                            */
/* ------------------------------------------------------------------------- */
static void size_mb_text(char *out, u32 bytes)
{
    u32 mb = bytes / (1024u * 1024u);
    char tmp[12];
    int n = 0;
    if (mb == 0) tmp[n++] = '0';
    while (mb) {
        tmp[n++] = (char)('0' + mb % 10);
        mb /= 10;
    }
    int k = 0;
    while (n) out[k++] = tmp[--n];
    out[k++] = ' ';
    out[k++] = 'M';
    out[k++] = 'B';
    out[k] = 0;
}

static void inst_account_body(int x, int y, int w, int h)
{
    int uy = y + S(78);
    int py = y + S(134);
    int cy = y + S(190);
    int fh = S(36);

    text_at(&g_font_title19, x + S(4), y + S(18), "Create your account",
            C_INK, 250);
    text_at(&g_font_ui13, x + S(4), y + S(36),
            "This account signs you in on the installed system.",
            0x68748F, 220);

    text_tracked(&g_font_ui13, x + S(4), y + S(68), "USERNAME",
                 0x8A94AE, 220, 2);
    draw_field(x + S(4), uy, w - S(8), fh, inst_focus == 0,
               inst_user, "your username", 0);

    text_tracked(&g_font_ui13, x + S(4), y + S(124), "PASSWORD",
                 0x8A94AE, 220, 2);
    draw_field(x + S(4), py, w - S(8), fh, inst_focus == 1,
               inst_pass, "4 to 40 characters", 1);

    text_tracked(&g_font_ui13, x + S(4), y + S(180), "CONFIRM PASSWORD",
                 0x8A94AE, 220, 2);
    draw_field(x + S(4), cy, w - S(8), fh, inst_focus == 2,
               inst_confirm, "type it again", 1);

    text_at(&g_font_ui13, x + S(4), y + S(238),
            "2-20 lowercase characters, starting with a letter.",
            0x58658A, 210);
    text_at(&g_font_ui13, x + S(4), y + S(254),
            "The password is stored as PBKDF2-HMAC-SHA1 in /System/users.",
            0x58658A, 210);

    if (inst_error[0])
        text_fit(&g_font_ui13, x + S(4), y + S(282), inst_error,
                 w - S(8), 0xB24343, 240);

    int by = y + h - S(44);
    int hot = point_in(x, by, w, S(38), mouse_x, mouse_y);
    gfx_shadow_round(x, by + S(3), w, S(38), S(13), S(8), 0x050B18, 60);
    gfx_fill_round(x, by, w, S(38), S(12),
                   hot ? 0x4D82FFu : C_ACCENT, 255);
    text_center(&g_font_ui15sb, x + w / 2, by + S(25),
                "Continue to disk", 0xFFFFFF, 250);
}

static int inst_account_commit(void)
{
    inst_error[0] = 0;
    if (accounts_validate_name(inst_user, inst_error,
                               sizeof(inst_error)) != 0) {
        inst_focus = 0;
        return 0;
    }
    if (accounts_validate_pass(inst_pass, inst_error,
                               sizeof(inst_error)) != 0) {
        inst_focus = 1;
        return 0;
    }
    if (strcmp(inst_pass, inst_confirm) != 0) {
        path_copy(inst_error, "Passwords do not match", sizeof(inst_error));
        inst_focus = 2;
        return 0;
    }

    installer_set_account(inst_user, inst_pass);
    if (!installer_account_ready()) {
        path_copy(inst_error, "That account could not be used",
                  sizeof(inst_error));
        return 0;
    }

    inst_error[0] = 0;
    inst_confirm[0] = 0;
    inst_stage = 1;
    inst_focus = 0;
    return 1;
}

static int inst_account_click(int x, int y, int w, int h, int mx, int my)
{
    int uy = y + S(78);
    int py = y + S(134);
    int cy = y + S(190);
    int fh = S(36);

    if (point_in(x + S(4), uy, w - S(8), fh, mx, my)) {
        inst_focus = 0;
        return 1;
    }
    if (point_in(x + S(4), py, w - S(8), fh, mx, my)) {
        inst_focus = 1;
        return 1;
    }
    if (point_in(x + S(4), cy, w - S(8), fh, mx, my)) {
        inst_focus = 2;
        return 1;
    }
    int by = y + h - S(44);
    if (point_in(x, by, w, S(38), mx, my))
        inst_account_commit();
    return 1;
}

static void inst_account_key(int c)
{
    if (c == KEY_TAB) {
        inst_focus = (inst_focus + 1) % 3;
        return;
    }
    if (c == KEY_ENTER) {
        if (inst_focus < 2)
            inst_focus++;
        else
            inst_account_commit();
        return;
    }
    if (c == KEY_ESC) {
        inst_error[0] = 0;
        return;
    }
    if (c == KEY_BACK) {
        char *buf = inst_focus == 0 ? inst_user
                   : inst_focus == 1 ? inst_pass : inst_confirm;
        int n = (int)strlen(buf);
        if (n > 0) buf[n - 1] = 0;
        inst_error[0] = 0;
        return;
    }
    if (c < 0x20 || c >= 0x7F)
        return;

    inst_error[0] = 0;
    char *buf = inst_focus == 0 ? inst_user
               : inst_focus == 1 ? inst_pass : inst_confirm;
    int max = inst_focus == 0 ? USER_NAME_MAX : USER_PASS_MAX;
    if (inst_focus == 0) {
        if (c == ' ')
            return;
        if (c >= 'A' && c <= 'Z')
            c = c - 'A' + 'a';
    }
    int n = (int)strlen(buf);
    if (n < max) {
        buf[n] = (char)c;
        buf[n + 1] = 0;
    }
}

static void app_installer_body(int x, int y, int w, int h)
{
    if (inst_stage == 0) {
        inst_account_body(x, y, w, h);
        return;
    }

    int count = installer_drive_count();
    int rh = S(52);
    int ry = y + S(56);
    int phase = installer.phase;

    text_at(&g_font_title19, x + S(4), y + S(18), "Install ReverticalOS",
            C_INK, 250);
    char subtitle[100];
    int sn = 0;
    const char *who = installer.account_user[0] ? installer.account_user
                                                 : "no account";
    const char *pre = "Account: ";
    while (*pre && sn < 99) subtitle[sn++] = *pre++;
    for (int i = 0; who[i] && sn < 99; i++) subtitle[sn++] = who[i];
    const char *tail = installer.boot_dev < 0
        ? "  ·  live CD, choose a target disk"
        : "  ·  choose a target disk";
    for (int i = 0; tail[i] && sn < 99; i++) subtitle[sn++] = tail[i];
    subtitle[sn] = 0;
    text_fit(&g_font_ui13, x + S(4), y + S(36), subtitle,
             w - S(120), 0x68748F, 220);

    const char *change = "Change account";
    int change_w = tw(&g_font_ui13, change) + S(14);
    int change_x = x + w - change_w;
    int change_hot = point_in(change_x, y, change_w, S(24),
                              mouse_x, mouse_y);
    if (change_hot)
        gfx_fill_round(change_x, y - S(2), change_w, S(24), S(8),
                       0xE8F0FE, 230);
    text_at(&g_font_ui13, change_x + S(7), y + S(15), change,
            C_ACCENT, 235);

    for (int i = 0; i < count && i < 4; i++) {
        if (!blk_is_disk(i))
            continue;
        int yy = ry + i * rh;
        int sel = installer_target() == i;
        gfx_panel(x, yy, w, rh - S(6), S(11),
                  sel ? 0xEFF4FF : 0xFFFFFF, sel ? 235 : 150,
                  sel ? C_ACCENT : 0xDCE4F2, sel ? 210 : 150);
        int cy = yy + (rh - S(6)) / 2;
        gfx_fill_circle(x + S(18), cy, S(8),
                        sel ? C_ACCENT : 0xE2E8F4, 255);
        if (sel)
            gfx_fill_circle(x + S(18), cy, S(3), 0xFFFFFF, 255);

        const char *model = disk_model(i);
        if (!model[0])
            model = "ATA disk";
        text_fit(&g_font_ui15sb, x + S(38), yy + S(23), model,
                 w - S(150), C_INK, 245);

        char cap[24];
        size_mb_text(cap, disk_size_bytes(i));
        text_at(&g_font_ui13, x + S(38), yy + S(39), cap, C_MUTED, 210);

        if (i == installer.boot_dev) {
            int cw = tw(&g_font_ui13, "RUNNING") + S(16);
            gfx_fill_round(x + w - cw - S(10),
                           yy + (rh - S(6) - S(20)) / 2, cw, S(20), S(10),
                           0xE8F0FE, 235);
            text_center(&g_font_ui13, x + w - S(10) - cw / 2,
                        yy + (rh - S(6)) / 2 + S(4), "RUNNING", C_ACCENT, 235);
        }
    }

    if (installer_disk_count() == 0)
        text_at(&g_font_ui13, x + S(4), ry + S(22),
                "No ATA disks were detected.", 0xB24343, 220);

    int sy = ry + 4 * rh + S(2);

    if (phase != INSTALL_IDLE) {
        text_at(&g_font_ui13, x + S(4), sy + S(10), installer.status,
                C_INK, 240);

        char pct[8];
        int p = installer.percent;
        int k = 0;
        if (p >= 100) {
            pct[k++] = '1'; pct[k++] = '0'; pct[k++] = '0';
        } else if (p >= 10) {
            pct[k++] = (char)('0' + p / 10);
            pct[k++] = (char)('0' + p % 10);
        } else {
            pct[k++] = (char)('0' + p);
        }
        pct[k++] = '%';
        pct[k] = 0;
        text_at(&g_font_ui13, x + w - tw(&g_font_ui13, pct), sy + S(10),
                pct, C_MUTED, 220);

        int state = GUI_PROGRESS_RUNNING;
        if (phase == INSTALL_DONE)
            state = GUI_PROGRESS_DONE;
        else if (phase == INSTALL_FAILED)
            state = GUI_PROGRESS_FAILED;
        GuiRect bar = { x + S(4), sy + S(20), w - S(8), S(6) };
        gui_progress(bar, p * 10, state, (int)(ui_now / 8));

        int lines = installer.log_count;
        int first = lines > 3 ? lines - 3 : 0;
        for (int i = first; i < lines; i++) {
            int ly = sy + S(42) + (i - first) * S(16);
            gfx_fill_circle(x + S(8), ly - S(4), S(2), 0x9BB0CC, 220);
            text_fit(&g_font_ui13, x + S(16), ly, installer.log[i],
                     w - S(20), 0x58658A, 215);
        }
    } else if (count > 0) {
        text_at(&g_font_ui13, x + S(4), sy + S(22),
                "The installer writes an MBR, the bootloader, the kernel and",
                0x58658A, 215);
        text_at(&g_font_ui13, x + S(4), sy + S(38),
                "a fresh RVFS volume - then marks the disk as installed.",
                0x58658A, 215);
    }

    int by = y + h - S(44);
    u32 fill = C_ACCENT;
    const char *label = "Erase and install";
    if (phase == INSTALL_RUNNING) {
        fill = 0xC9D4E6;
        label = "Installing - please wait";
    } else if (phase == INSTALL_DONE) {
        fill = C_GREEN;
        if (installer.boot_dev < 0)
            label = "Restart live CD";
        else
            label = installer.target == installer.boot_dev ? "Restart now"
                                                           : "Restart live system";
    } else if (phase == INSTALL_FAILED) {
        label = "Try again";
    } else if (inst_wipe_confirm) {
        fill = C_RED;
        label = "Click again to erase the disk";
    }

    if (phase == INSTALL_IDLE && count > 0)
        text_at(&g_font_ui13, x + S(4), by - S(10),
                "All partitions on the selected disk will be destroyed.",
                0xB24343, 215);

    if (phase == INSTALL_DONE) {
        const char *model = disk_model(installer.target);
        if (!model[0])
            model = "the selected disk";
        const char *prefix = "Installed to ";
        int hx = x + S(4);
        int hy = by - S(34);
        text_at(&g_font_ui13, hx, hy, prefix, C_MUTED, 220);
        text_at(&g_font_ui13, hx + tw(&g_font_ui13, prefix), hy, model,
                C_INK, 240);

        if (installer.boot_dev < 0) {
            text_at(&g_font_ui13, hx, hy + S(16),
                    "Installed. Eject the CD and boot this disk on its own.",
                    0x58658A, 215);
        } else if (installer.target != installer.boot_dev) {
            text_at(&g_font_ui13, hx, hy + S(16),
                    "That disk is not the boot disk - start it from the VM's "
                    "boot order.", 0x58658A, 215);
        } else {
            text_at(&g_font_ui13, hx, hy + S(16),
                    "Restarting this disk boots the installed system.",
                    0x58658A, 215);
        }
    }

    gfx_shadow_round(x, by + S(3), w, S(38), S(13), S(8), 0x050B18, 60);
    gfx_fill_round(x, by, w, S(38), S(12), fill, 255);
    text_center(&g_font_ui15sb, x + w / 2, by + S(25), label,
                0xFFFFFF, 250);
}

static int app_installer_click(int x, int y, int w, int h, int mx, int my)
{
    if (inst_stage == 0)
        return inst_account_click(x, y, w, h, mx, my);

    if (installer.phase == INSTALL_RUNNING)
        return 1;

    const char *change = "Change account";
    int change_w = tw(&g_font_ui13, change) + S(14);
    if (point_in(x + w - change_w, y, change_w, S(24), mx, my)) {
        inst_stage = 0;
        inst_focus = 0;
        inst_error[0] = 0;
        return 1;
    }

    int count = installer_drive_count();
    int rh = S(52);
    int ry = y + S(56);
    for (int i = 0; i < count && i < 4; i++) {
        if (!blk_is_disk(i))
            continue;
        int yy = ry + i * rh;
        if (point_in(x, yy, w, rh - S(6), mx, my)) {
            installer_select(i);
            inst_wipe_confirm = 0;
            return 1;
        }
    }

    int by = y + h - S(44);
    if (point_in(x, by, w, S(38), mx, my)) {
        if (installer.phase == INSTALL_DONE) {
            start_power(1);
            return 1;
        }
        if (installer.phase == INSTALL_FAILED) {
            installer_select(installer.target);
            return 1;
        }
        if (installer.phase == INSTALL_IDLE && installer_disk_count() > 0) {
            if (!inst_wipe_confirm) {
                inst_wipe_confirm = 1;
            } else {
                inst_wipe_confirm = 0;
                installer_start(installer.target);
            }
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/*  Live-environment desktop shortcut                                         */
/* ------------------------------------------------------------------------- */
static void shortcut_rect(int *x, int *y, int *w, int *h)
{
    *w = S(296);
    *h = S(78);
    *x = S(22);
    *y = S(18);
}

static void draw_shortcut(void)
{
    if (!live_env)
        return;
    int x, y, w, h;
    shortcut_rect(&x, &y, &w, &h);

    if (shortcut_hover)
        gfx_shadow_round(x, y + S(4), w, h, S(18), S(12), 0x050B18, 70);
    glass(x, y, w, h, S(18), 1);
    if (shortcut_hover)
        gfx_fill_round(x, y, w, h, S(18), 0xFFFFFF, 70);

    if (a_dock[APP_INSTALLER].pixels)
        gfx_blit(&a_dock[APP_INSTALLER], x + S(14), y + (h - S(48)) / 2);

    text_at(&g_font_ui15sb, x + S(74), y + S(31), "Install ReverticalOS",
            C_INK, 250);
    text_at(&g_font_ui13, x + S(74), y + S(50),
            "Live system  ·  choose a target disk", 0x68748F, 215);

    int cx = x + w - S(20);
    int cy = y + h / 2;
    line(cx - S(4), cy - S(4), cx, cy, 0x93A0B8, 220);
    line(cx, cy, cx - S(4), cy + S(4), 0x93A0B8, 220);
}

/* ------------------------------------------------------------------------- */
/*  Window chrome                                                             */
/* ------------------------------------------------------------------------- */
/* Three short strokes in the bottom-right corner: the window says it can be
   resized, and the strokes light up when the pointer is over the grip. */
static void draw_resize_grip(int x, int y, int w, int h, int app)
{
    u32 color = (resize_hover == app) ? C_ACCENT : 0xAEBBD2u;
    int gx = x + w - S(16);
    int gy = y + h - S(8);
    for (int k = 0; k < 3; k++) {
        int len = S(4) + k * S(3);
        gfx_fill_rect(gx + k * S(4), gy - k * S(4), len, 1, color);
    }
}

static void draw_window(int app)
{
    Window *w = &wins[app];
    if (!window_visible(app)) return;

    int x = w->x, y = w->y;
    u64 age = ui_now - w->open_time;
    if (age < 190)
        y += (int)((190 - age) * (u64)S(16) / 190);
    if (y + w->h > screen_h) y = screen_h - w->h;

    GuiRect frame = { x, y, w->w, w->h };
    gui_window_frame(frame, w->title[0] ? w->title : app_names[app],
                     app_tint(app), min_hover == app, close_hover == app);

    int cx = x + S(14);
    int cy = y + S(58);
    int cw = w->w - S(28);
    int ch = w->h - S(72);

    gfx_set_clip(cx, cy, cw, ch);
    switch (app) {
    case APP_BROWSER:  app_browser_body(cx, cy, cw, ch); break;
    case APP_FILES:    app_files_body(cx, cy, cw, ch); break;
    case APP_SETTINGS: app_settings_body(cx, cy, cw, ch); break;
    case APP_INSTALLER: app_installer_body(cx, cy, cw, ch); break;
    case APP_CONSOLE:  app_console_body(cx, cy, cw, ch); break;
    case APP_DISPLAY:  app_display_body(cx, cy, cw, ch); break;
    case APP_DOWNLOADS: app_downloads_body(cx, cy, cw, ch); break;
    default:
        if (app >= APP_MOD0)
            rv_gui_slot_paint(app - APP_MOD0, cx, cy, cw, ch);
        break;
    }
    gfx_reset_clip();
    draw_resize_grip(x, y, w->w, w->h, app);
}

/* ------------------------------------------------------------------------- */
/*  Desktop furniture                                                         */
/* ------------------------------------------------------------------------- */
static void draw_tooltip(const char *label, int cx, int above_y);

static void draw_pill(void)
{
    glass(L.pill_x, L.pill_y, L.pill_w, L.pill_h, S(17), 1);
    int start_right = L.text_x + tw(&g_font_title19, "ReverticalOS") + S(9);
    int start_hot = point_in(L.pill_x, L.pill_y, start_right - L.pill_x,
                             L.pill_h, mouse_x, mouse_y);
    if (start_open || start_hot) {
        gfx_fill_round(L.pill_x + S(5), L.pill_y + S(5),
                       start_right - L.pill_x - S(5), L.pill_h - S(10),
                       S(13), 0xE8F0FE, 230);
    }
    if (a_logo_sm.pixels)
        gfx_blit(&a_logo_sm, L.logo_x, L.logo_y);
    text_at(&g_font_title19, L.text_x, L.text_baseline, "ReverticalOS",
            C_INK, 250);
    if (start_hot && !start_open)
        draw_tooltip("Start menu", (L.pill_x + start_right) / 2, L.pill_y);

    static const char *tips[4] = {
        "Search", "Switch windows", "Files", "Notifications"
    };
    for (int i = 0; i < 4; i++) {
        int ix = L.nav_x[i];
        int iy = L.nav_y;
        if (nav_hover == i) {
            gfx_fill_round(ix - S(6), iy - S(6), L.nav_size + S(12),
                           L.nav_size + S(12), S(10), 0xFFFFFF, 105);
        }
        if (a_nav[i].pixels)
            gfx_blit(&a_nav[i], ix, iy);
        if (nav_hover == i)
            draw_tooltip(tips[i], ix + L.nav_size / 2, L.pill_y);
    }

    if (notif_unread() > 0) {
        int bx = L.nav_x[3] + L.nav_size - S(2);
        int by = L.nav_y + S(3);
        gfx_fill_circle(bx, by, S(4), C_PANEL, 240);
        gfx_fill_circle(bx, by, S(3), C_RED, 255);
    }
}

static void draw_tooltip(const char *label, int cx, int above_y)
{
    int w = tw(&g_font_ui13, label) + S(22);
    int h = S(25);
    int x = cx - w / 2;
    x = iclamp(x, S(6), screen_w - w - S(6));
    int y = above_y - h - S(10);
    gfx_shadow_round(x, y, w, h, h / 2, S(8), 0x050B18, 70);
    gfx_fill_round(x, y, w, h, h / 2, 0x101C38, 238);
    text_center(&g_font_ui13, x + w / 2, y + h / 2 + S(5), label,
                0xFFFFFF, 240);
}

static void draw_dock(void)
{
    glass(L.dock_x, L.dock_y, L.dock_w, L.dock_h, S(18), 1);

    static const char *tips[APP_COUNT] = {
        "Browser", "Files", "Settings", "Revertical AI", "Installer",
        "Program Output", "Display"
    };
    for (int i = 0; i < DOCK_APPS; i++) {
        int ix = L.dock_ix[i];
        int iy = L.dock_iy;
        int lift = 0;
        if (dock_hover == i) {
            lift = S(3);
            gfx_fill_round(ix - S(5), iy - S(5) - lift, L.dock_size + S(10),
                           L.dock_size + S(10), S(12), 0xFFFFFF, 120);
        }
        if (a_dock[i].pixels)
            gfx_blit(&a_dock[i], ix, iy - lift);
        if (wins[i].open) {
            int dy2 = L.dock_y + L.dock_h - S(7);
            if (wins[i].minimized)
                gfx_fill_circle(ix + L.dock_size / 2, dy2, S(2),
                                0x93A0B8, 200);
            else
                gfx_fill_circle(ix + L.dock_size / 2, dy2, S(2),
                                C_ACCENT, 230);
        }
        if (dock_hover == i)
            draw_tooltip(tips[i], ix + L.dock_size / 2, L.dock_y);
    }
    (void)tips;
}

static void draw_card(void)
{
    glass(L.card_x, L.card_y, L.card_w, L.card_h, S(21), 1);

    gfx_panel(L.top_x, L.top_y, L.top_w, L.top_h, S(13),
              0xFFFFFF, 125, 0xFFFFFF, 160);
    text_center(&g_font_title19, L.top_x + L.top_w / 2,
                L.top_y + S(26), clock_text, C_INK, 250);
    text_center(&g_font_ui13, L.top_x + L.top_w / 2,
                L.top_y + S(42), date_text, 0x596686, 230);

    GuiRect card = { L.bot_x, L.bot_y, L.bot_w, L.bot_h };
    gui_rainbow_border(card, S(15));
    gfx_fill_round(L.bot_x + S(2), L.bot_y + S(2), L.bot_w - S(4),
                   L.bot_h - S(4), S(13), 0xFFFFFF, 132);
    text_at(&g_font_ui15sb, L.bot_x + S(14), L.bot_y + L.bot_h / 2 + S(5),
            "84%", C_INK, 245);

    if (a_bars.pixels)
        gfx_blit(&a_bars, L.bot_x + L.bot_w - S(13) - (int)a_bars.width,
                 L.bot_y + (L.bot_h - (int)a_bars.height) / 2);
    if (a_wifi.pixels)
        gfx_blit(&a_wifi, L.bot_x + L.bot_w - S(25) - (int)a_wifi.width
                 - (int)a_bars.width,
                 L.bot_y + (L.bot_h - (int)a_wifi.height) / 2);
}

/* ------------------------------------------------------------------------- */
/*  Notifications                                                             */
/* ------------------------------------------------------------------------- */
static void notif_push(const char *text, u32 color)
{
    if (notif_count >= NOTIF_MAX) {
        for (int i = 1; i < NOTIF_MAX; i++)
            notifs[i - 1] = notifs[i];
        notif_count = NOTIF_MAX - 1;
    }
    Notif *n = &notifs[notif_count++];
    int i = 0;
    while (text[i] && i < (int)sizeof(n->text) - 1) {
        n->text[i] = text[i];
        i++;
    }
    n->text[i] = 0;
    n->color = color;
    n->time = ui_now;
    n->read = 0;
}

static int notif_unread(void)
{
    int n = 0;
    for (int i = 0; i < notif_count; i++)
        if (!notifs[i].read) n++;
    return n;
}

static int toast_active(void)
{
    for (int i = 0; i < notif_count; i++) {
        if (ui_now - notifs[i].time < 5200)
            return 1;
    }
    return 0;
}

static void draw_toasts(void)
{
    int shown = 0;
    int tw_ = S(306);
    int th = S(52);
    int x = screen_w - tw_ - S(18);
    for (int i = notif_count - 1; i >= 0 && shown < 3; i--) {
        Notif *n = &notifs[i];
        if (ui_now - n->time >= 5200)
            continue;
        int y = S(18) + shown * (th + S(9));
        gfx_shadow_round(x, y + S(3), tw_, th, S(14), S(10), 0x050B18, 70);
        gfx_panel(x, y, tw_, th, S(14), C_PANEL, 242, 0xFFFFFF, 190);
        gfx_fill_round(x, y + S(8), S(4), th - S(16), S(2), n->color, 240);
        text_at(&g_font_ui15sb, x + S(16), y + S(22), "ReverticalOS",
                C_INK, 240);
        text_fit(&g_font_ui13, x + S(16), y + S(39), n->text,
                 tw_ - S(28), 0x4A5670, 230);
        shown++;
    }
}

static void notif_panel_rect(int *x, int *y, int *w, int *h)
{
    int row = S(34);
    int count = notif_count < 1 ? 1 : notif_count;
    int ww = S(324);
    int hh = S(44) + count * row + S(38);
    int xx = L.pill_x;
    int yy = L.pill_y - hh - S(12);
    if (yy < S(8)) {
        yy = S(8);
        hh = L.pill_y - S(20);
    }
    *x = xx;
    *y = yy;
    *w = ww;
    *h = hh;
}

static void draw_notifications(void)
{
    if (!notif_open) return;
    int x, y, w, h;
    notif_panel_rect(&x, &y, &w, &h);
    gfx_shadow_round(x, y + S(4), w, h, S(18), S(14), 0x050B18, 80);
    gfx_panel(x, y, w, h, S(18), C_PANEL, 242, 0xFFFFFF, 185);
    text_at(&g_font_ui15sb, x + S(16), y + S(28), "Notifications",
            C_INK, 250);

    int unread = notif_unread();
    char badge[10];
    int n = 0;
    if (unread > 9) {
        badge[n++] = '9';
        badge[n++] = '+';
    } else {
        badge[n++] = (char)('0' + unread);
    }
    badge[n++] = ' ';
    badge[n++] = 'N';
    badge[n++] = 'E';
    badge[n++] = 'W';
    badge[n] = 0;
    text_tracked(&g_font_ui13, x + w - S(16) - tw(&g_font_ui13, badge),
                 y + S(28), badge, unread ? C_ACCENT : 0x8A94AE,
                 unread ? 220 : 160, 1);

    int row = S(34);
    int ry = y + S(44);
    if (notif_count == 0) {
        text_at(&g_font_ui13, x + S(18), ry + S(21),
                "You're all caught up.", C_MUTED, 210);
    } else {
        for (int i = 0; i < notif_count; i++) {
            Notif *nt = &notifs[i];
            int yy = ry + i * row;
            if (i == notif_hover) {
                gfx_fill_round(x + S(10), yy, w - S(20), row - S(3),
                               S(9), 0xFFFFFF, 150);
            }
            gfx_fill_circle(x + S(23), yy + S(15), S(4),
                            nt->read ? 0xC3CCDD : nt->color,
                            nt->read ? 170 : 255);
            text_fit(&g_font_ui13, x + S(36), yy + S(19), nt->text,
                     w - S(54), nt->read ? 0x7C87A0 : C_INK,
                     nt->read ? 190 : 242);
        }
    }

    if (notif_count > 0) {
        int cy = y + h - S(30);
        text_at(&g_font_ui13, x + S(16), cy + S(12),
                "Click an item to mark it read", 0x8A94AE, 190);
        const char *clear = "Clear all";
        int cw = tw(&g_font_ui13, clear) + S(18);
        int cx = x + w - cw - S(10);
        int hot = point_in(cx, cy - S(2), cw, S(22), mouse_x, mouse_y);
        if (hot)
            gfx_fill_round(cx, cy - S(2), cw, S(22), S(8),
                           0xE8F0FE, 240);
        text_center(&g_font_ui13, cx + cw / 2, cy + S(12), clear,
                    C_ACCENT, 235);
    }
}

/* ------------------------------------------------------------------------- */
/*  Cursor                                                                    */
/* ------------------------------------------------------------------------- */
/* The pointer is drawn here, using the save-under buffer declared with the
   other frame state above. */
static int cursor_bounds(int *x, int *y, int *w, int *h)
{
    if (!a_cursor.pixels || !a_cursor.width || !a_cursor.height)
        return 0;
    int x0 = mouse_x < 0 ? 0 : mouse_x;
    int y0 = mouse_y < 0 ? 0 : mouse_y;
    int x1 = mouse_x + (int)a_cursor.width;
    int y1 = mouse_y + (int)a_cursor.height;
    if (x1 > (int)gfx.width) x1 = (int)gfx.width;
    if (y1 > (int)gfx.height) y1 = (int)gfx.height;
    if (x0 >= x1 || y0 >= y1)
        return 0;
    *x = x0;
    *y = y0;
    *w = x1 - x0;
    *h = y1 - y0;
    return 1;
}

static void draw_cursor_hide(void)
{
    if (!cursor_saved)
        return;
    for (int row = 0; row < cursor_sh; row++) {
        memcpy(gfx.back + (u32)(cursor_sy + row) * gfx.width + (u32)cursor_sx,
               cursor_under + (u32)row * (u32)cursor_sw,
               (size_t)cursor_sw * 4);
    }
    cursor_saved = 0;
}

static void draw_cursor(void)
{
    if (!a_cursor.pixels) return;
    if (!cursor_composited) {
        gfx_blit(&a_cursor, mouse_x, mouse_y);
        return;
    }
    int x, y, w, h;
    if (cursor_bounds(&x, &y, &w, &h)) {
        for (int row = 0; row < h; row++) {
            memcpy(cursor_under + (u32)row * (u32)w,
                   gfx.back + (u32)(y + row) * gfx.width + (u32)x,
                   (size_t)w * 4);
        }
        cursor_sx = x;
        cursor_sy = y;
        cursor_sw = w;
        cursor_sh = h;
        cursor_saved = 1;
    }
    gfx_blit(&a_cursor, mouse_x, mouse_y);
}

/* ------------------------------------------------------------------------- */
/*  Start menu                                                                */
/* ------------------------------------------------------------------------- */
static int start_row_h(void)
{
    return S(31);
}

static void start_rect(int *x, int *y, int *w, int *h)
{
    int row = start_row_h();
    int ww = S(292);
    int hh = S(10) + S(38) + APP_FIRSTPARTY * row + S(9) +
             START_ACTIONS * row + S(8);
    int xx = L.pill_x;
    int yy = L.pill_y - hh - S(10);
    if (yy < S(8))
        yy = S(8);
    *x = xx;
    *y = yy;
    *w = ww;
    *h = hh;
}

static int start_row_y(int menu_y, int index)
{
    int row = start_row_h();
    if (index < APP_FIRSTPARTY)
        return menu_y + S(10) + S(38) + index * row;
    return menu_y + S(10) + S(38) + APP_FIRSTPARTY * row + S(9) +
           (index - APP_FIRSTPARTY) * row;
}

static int start_button_hit(int mx, int my)
{
    int right = L.text_x + tw(&g_font_title19, "ReverticalOS") + S(10);
    return point_in(L.pill_x, L.pill_y, right - L.pill_x, L.pill_h, mx, my);
}

static int start_row_hit(int mx, int my)
{
    int x, y, w, h;
    start_rect(&x, &y, &w, &h);
    if (!point_in(x, y, w, h, mx, my))
        return -1;
    int row = start_row_h();
    for (int i = 0; i < START_ENTRIES; i++) {
        int ry = start_row_y(y, i);
        if (point_in(x + S(8), ry, w - S(16), row - S(3), mx, my))
            return i;
    }
    return -1;
}

static void start_icon_power(int cx, int cy, u32 color)
{
    for (int i = 0; i < 11; i++) {
        int a = (35 + i * 29) * 256 / 360;
        int px = cx + cos_i(a) * S(6) / 65536;
        int py = cy + sin_i(a) * S(6) / 65536;
        gfx_fill_circle(px, py, S(1), color, 240);
    }
    gfx_fill_round(cx - S(1), cy - S(8), S(2), S(8), S(1), color, 240);
}

static void start_icon_restart(int cx, int cy, u32 color)
{
    for (int i = 0; i < 12; i++) {
        int a = i * 30 * 256 / 360;
        int px = cx + cos_i(a) * S(6) / 65536;
        int py = cy + sin_i(a) * S(6) / 65536;
        gfx_fill_circle(px, py, S(1), color, 235);
    }
    line(cx + S(3), cy - S(8), cx + S(8), cy - S(6), color, 240);
    line(cx + S(8), cy - S(6), cx + S(6), cy - S(1), color, 240);
}

static void draw_start_menu(void)
{
    if (!start_open)
        return;
    int x, y, w, h;
    start_rect(&x, &y, &w, &h);
    int row = start_row_h();

    gfx_shadow_round(x, y + S(6), w, h, S(19), S(18), 0x050B18, 85);
    gfx_panel(x, y, w, h, S(19), C_PANEL, 246, 0xFFFFFF, 195);

    const char *who = accounts_current_valid() ? accounts_current()
                                               : "Live session";
    text_tracked(&g_font_ui13, x + S(16), y + S(24), "REVERTICALOS",
                 0x8A94AE, 220, 2);
    text_fit(&g_font_ui13, x + w - S(16) - tw(&g_font_ui13, who),
             y + S(24), who, S(120), C_INK, 230);
    gfx_fill_rect(x + S(12), y + S(32), w - S(24), 1, C_LINE);

    for (int i = 0; i < START_ENTRIES; i++) {
        int ry = start_row_y(y, i);
        int hot = (i == start_hover) ||
                  (start_hover < 0 && i == start_sel);

        if (i == APP_FIRSTPARTY)
            gfx_fill_rect(x + S(12), ry - S(5), w - S(24), 1, C_LINE);

        if (hot)
            gfx_fill_round(x + S(8), ry, w - S(16), row - S(3), S(9),
                           0xE8F0FE, 235);

        int cy = ry + (row - S(3)) / 2;
        if (i < APP_FIRSTPARTY) {
            draw_badge(x + S(22), cy, app_tint(i), S(4));
            text_at(&g_font_ui13, x + S(38), cy + S(5), app_names[i],
                    C_INK, 245);
        } else {
            int a = i - APP_FIRSTPARTY;
            if (a == 0) {
                draw_lock(x + S(22), cy, C_INK);
                text_at(&g_font_ui13, x + S(38), cy + S(5), "Lock",
                        C_INK, 245);
            } else if (a == 1) {
                start_icon_power(x + S(22), cy, C_RED);
                text_at(&g_font_ui13, x + S(38), cy + S(5), "Shut down",
                        C_INK, 245);
            } else {
                start_icon_restart(x + S(22), cy, C_INK);
                text_at(&g_font_ui13, x + S(38), cy + S(5), "Restart",
                        C_INK, 245);
            }
        }
    }
}

static void start_power(int restart)
{
    start_open = 0;
    notif_open = 0;
    inst_wipe_confirm = 0;
    drag_app = -1;
    screen_mode = SCREEN_POWER;
    power_action = restart;
    power_at = ui_now;
}

static void start_activate(int index)
{
    if (index < 0 || index >= START_ENTRIES)
        return;

    start_open = 0;
    if (index < APP_FIRSTPARTY) {
        toggle_app(index);
        return;
    }

    int action = index - APP_FIRSTPARTY;
    if (installer_installing()) {
        notif_push("Installation is still running", C_RED);
        return;
    }
    if (action == 0) {
        if (!accounts_current_valid()) {
            notif_push("Install ReverticalOS to create an account", C_RED);
            return;
        }
        screen_mode = SCREEN_LOCK;
        auth_focus = 0;
        auth_error[0] = 0;
        login_pass[0] = 0;
        return;
    }
    start_power(action == 2);
}

/* ------------------------------------------------------------------------- */
/*  Login, lock and power screens                                             */
/* ------------------------------------------------------------------------- */
typedef struct {
    int x, y, w, h;
    int ux, uy, uw, uh;
    int px, py, pw, ph;
    int bx, by, bw, bh;
} AuthLayout;

static void auth_layout(AuthLayout *a, int lock)
{
    a->w = S(430);
    a->h = lock ? S(336) : S(388);
    a->x = (screen_w - a->w) / 2;
    a->y = (screen_h - a->h) / 2;

    a->ux = a->x + S(38);
    a->uw = a->w - S(76);
    a->uh = S(36);
    a->px = a->ux;
    a->pw = a->uw;
    a->ph = S(36);
    a->bx = a->ux;
    a->bw = a->uw;
    a->bh = S(38);

    if (lock) {
        a->uy = 0;
        a->py = a->y + S(162);
        a->by = a->y + S(232);
        a->bh = S(36);
    } else {
        a->uy = a->y + S(116);
        a->py = a->y + S(176);
        a->by = a->y + S(248);
    }
}

static void draw_field(int x, int y, int w, int h, int focused,
                       const char *text, const char *placeholder,
                       int password)
{
    GuiStyle style;
    GuiState st = { 0, 0, focused, 1, (int)((ui_now / 500) & 1) };
    GuiRect r = { x, y, w, h };

    gui_style_field(&style);
    gui_field(r, text, placeholder, password, &st, &style);
}

static void auth_subtitle(const char *text, int cx, int y)
{
    text_center(&g_font_ui13, cx, y, text, 0x68748F, 225);
}

static void auth_error_text(int cx, int y)
{
    if (!auth_error[0])
        return;
    gfx_fill_round(cx - S(190), y - S(15), S(380), S(24), S(7),
                   0xFFECEE, 235);
    text_center(&g_font_ui13, cx, y + S(1), auth_error, 0xB24343, 240);
}

static void auth_button(int x, int y, int w, int h, const char *label)
{
    GuiStyle style;
    GuiState st = { point_in(x, y, w, h, mouse_x, mouse_y), 0, 0, 1, 0 };
    GuiRect r = { x, y, w, h };

    gui_style_primary(&style);
    gui_button(r, label, &st, &style);
}

static void draw_login_screen(void)
{
    gfx_copy_wallpaper();
    gfx_fill_rect_a(0, 0, screen_w, screen_h, 0x07101F, 125);

    AuthLayout a;
    auth_layout(&a, 0);
    int cx = a.x + a.w / 2;

    gfx_shadow_round(a.x, a.y + S(8), a.w, a.h, S(22), S(22),
                     0x030814, 110);
    gfx_panel(a.x, a.y, a.w, a.h, S(22), C_PANEL, 242, 0xFFFFFF, 190);

    if (a_logo_sm.pixels)
        gfx_blit(&a_logo_sm, a.x + S(38), a.y + S(24));
    text_at(&g_font_title19, a.x + S(78), a.y + S(48), "ReverticalOS",
            C_INK, 250);
    auth_subtitle("Sign in to your account", cx, a.y + S(80));

    text_tracked(&g_font_ui13, a.ux, a.y + S(106), "USERNAME",
                 0x8A94AE, 220, 2);
    draw_field(a.ux, a.uy, a.uw, a.uh, auth_focus == 0,
               login_user, "your username", 0);

    text_tracked(&g_font_ui13, a.ux, a.y + S(166), "PASSWORD",
                 0x8A94AE, 220, 2);
    draw_field(a.px, a.py, a.pw, a.ph, auth_focus == 1,
               login_pass, "your password", 1);

    auth_error_text(cx, a.y + S(238));
    auth_button(a.bx, a.by, a.bw, a.bh, "Sign in");

    text_center(&g_font_ui13, cx, a.y + a.h - S(24),
                "Enter signs in  ·  Tab switches fields", 0x8A94AE, 200);
}

static void draw_lock_screen(void)
{
    gfx_copy_wallpaper();
    gfx_fill_rect_a(0, 0, screen_w, screen_h, 0x07101F, 145);

    AuthLayout a;
    auth_layout(&a, 1);
    int cx = a.x + a.w / 2;

    gfx_shadow_round(a.x, a.y + S(8), a.w, a.h, S(22), S(22),
                     0x030814, 110);
    gfx_panel(a.x, a.y, a.w, a.h, S(22), C_PANEL, 242, 0xFFFFFF, 190);

    const char *who = accounts_current();
    char initial = who[0] ? who[0] : 'R';
    if (initial >= 'a' && initial <= 'z')
        initial = (char)(initial - 'a' + 'A');
    gfx_fill_circle(cx, a.y + S(56), S(27), C_ACCENT, 80);
    gfx_fill_circle(cx, a.y + S(56), S(23), C_ACCENT, 255);
    char letter[2] = { initial, 0 };
    text_center(&g_font_title19, cx, a.y + S(64), letter, 0xFFFFFF, 255);

    text_center(&g_font_title19, cx, a.y + S(108), "Locked", C_INK, 250);
    text_center(&g_font_ui13, cx, a.y + S(128), who, 0x68748F, 230);

    text_tracked(&g_font_ui13, a.ux, a.y + S(152), "PASSWORD",
                 0x8A94AE, 220, 2);
    draw_field(a.px, a.py, a.pw, a.ph, 1, login_pass, "password", 1);

    auth_error_text(cx, a.y + S(222));
    auth_button(a.bx, a.by, a.bw, a.bh, "Unlock");

    text_center(&g_font_ui13, cx, a.y + a.h - S(22),
                "Press Enter to unlock", 0x8A94AE, 200);
}

static void power_card_rect(int *x, int *y, int *w, int *h)
{
    *w = S(470);
    *h = S(250);
    *x = (screen_w - *w) / 2;
    *y = (screen_h - *h) / 2;
}

static void draw_power_screen(void)
{
    gfx_copy_wallpaper();
    gfx_fill_rect_a(0, 0, screen_w, screen_h, 0x03101C, 175);

    int x, y, w, h;
    power_card_rect(&x, &y, &w, &h);
    int cx = x + w / 2;
    gfx_shadow_round(x, y + S(8), w, h, S(22), S(22), 0x02060F, 120);
    gfx_panel(x, y, w, h, S(22), C_PANEL, 242, 0xFFFFFF, 190);

    if (screen_mode == SCREEN_POWER) {
        /* Three orbiting dots make a tiny spinner without any timers. */
        for (int i = 0; i < 3; i++) {
            int a = ((int)(ui_now / 18) + i * 120) * 256 / 360;
            int px = cx + cos_i(a) * S(15) / 65536;
            int py = y + S(70) + sin_i(a) * S(15) / 65536;
            gfx_fill_circle(px, py, S(4), i == 0 ? C_ACCENT : 0x8FB2FF,
                            255 - i * 45);
        }
        text_center(&g_font_title19, cx, y + S(126),
                    power_action ? "Restarting" : "Shutting down",
                    C_INK, 250);
        text_center(&g_font_ui13, cx, y + S(150),
                    power_action ? "The machine will reset in a moment."
                                 : "Saving state and stopping the machine.",
                    0x68748F, 220);
        text_center(&g_font_ui13, cx, y + S(172),
                    power_action ? "Hold the reset button if nothing happens."
                                 : "ACPI is asked first; the reset line is the fallback.",
                    0x93A0B8, 190);
    } else {
        gfx_fill_circle(cx, y + S(64), S(24), 0xEAF6EF, 255);
        gfx_fill_circle(cx, y + S(64), S(17), C_GREEN, 255);
        line(cx - S(7), y + S(64), cx - S(1), y + S(70), 0xFFFFFF, 250);
        line(cx - S(1), y + S(70), cx + S(8), y + S(58), 0xFFFFFF, 250);

        text_center(&g_font_title19, cx, y + S(122),
                    "It is safe to switch off", C_INK, 250);
        text_center(&g_font_ui13, cx, y + S(146),
                    "The firmware did not accept the power-off request.",
                    0x68748F, 220);
        text_center(&g_font_ui13, cx, y + S(164),
                    "Close the VM or hold the power button to finish.",
                    0x93A0B8, 195);

        int bw = S(220), bh = S(38);
        int bx = cx - bw / 2, by = y + h - S(58);
        auth_button(bx, by, bw, bh, "Return to desktop");
    }
}

static void attempt_login(void)
{
    if (!login_user[0]) {
        path_copy(auth_error, "Enter your username", sizeof(auth_error));
        auth_focus = 0;
        return;
    }
    if (!login_pass[0]) {
        path_copy(auth_error, "Enter your password", sizeof(auth_error));
        auth_focus = 1;
        return;
    }
    if (!accounts_check(login_user, login_pass)) {
        path_copy(auth_error, "Incorrect username or password",
                  sizeof(auth_error));
        login_pass[0] = 0;
        auth_focus = 1;
        return;
    }

    auth_error[0] = 0;
    login_pass[0] = 0;
    screen_mode = SCREEN_DESKTOP;
    start_open = 0;
    notif_open = 0;
    char text[64];
    int n = 0;
    const char *p = "Signed in as ";
    while (*p && n < 63) text[n++] = *p++;
    for (int i = 0; accounts_current()[i] && n < 63; i++)
        text[n++] = accounts_current()[i];
    text[n] = 0;
    notif_push(text, C_GREEN);
}

static void attempt_unlock(void)
{
    if (!accounts_current_valid()) {
        screen_mode = SCREEN_LOGIN;
        auth_focus = 0;
        auth_error[0] = 0;
        return;
    }
    if (!login_pass[0]) {
        path_copy(auth_error, "Enter your password", sizeof(auth_error));
        return;
    }
    if (!accounts_check(accounts_current(), login_pass)) {
        path_copy(auth_error, "Incorrect password", sizeof(auth_error));
        login_pass[0] = 0;
        return;
    }
    auth_error[0] = 0;
    login_pass[0] = 0;
    screen_mode = SCREEN_DESKTOP;
    notif_push("Desktop unlocked", C_GREEN);
}

static void auth_append(char *buf, int max, int c, int lower)
{
    int n = (int)strlen(buf);
    if (n >= max - 1)
        return;
    if (c >= 'A' && c <= 'Z') {
        if (lower)
            c = c - 'A' + 'a';
    }
    buf[n] = (char)c;
    buf[n + 1] = 0;
}

static void auth_key(int c)
{
    if (screen_mode == SCREEN_LOGIN) {
        if (c == KEY_ESC) {
            auth_error[0] = 0;
            return;
        }
        if (c == KEY_TAB) {
            auth_focus = auth_focus ? 0 : 1;
            return;
        }
        if (c == KEY_ENTER) {
            if (auth_focus == 0) {
                if (!login_user[0]) {
                    path_copy(auth_error, "Enter your username",
                              sizeof(auth_error));
                    return;
                }
                auth_focus = 1;
                return;
            }
            attempt_login();
            return;
        }
        if (c == KEY_BACK) {
            char *buf = auth_focus ? login_pass : login_user;
            int n = (int)strlen(buf);
            if (n > 0) buf[n - 1] = 0;
            auth_error[0] = 0;
            return;
        }
        if (c >= 0x20 && c < 0x7F) {
            auth_error[0] = 0;
            if (auth_focus == 0) {
                if (c == ' ')
                    return;
                auth_append(login_user, sizeof(login_user), c, 1);
            } else {
                auth_append(login_pass, sizeof(login_pass), c, 0);
            }
        }
        return;
    }

    if (screen_mode == SCREEN_LOCK) {
        if (c == KEY_BACK || c == KEY_ESC) {
            login_pass[0] = 0;
            auth_error[0] = 0;
            return;
        }
        if (c == KEY_ENTER) {
            attempt_unlock();
            return;
        }
        if (c >= 0x20 && c < 0x7F) {
            auth_error[0] = 0;
            auth_append(login_pass, sizeof(login_pass), c, 0);
        }
        return;
    }

    if (screen_mode == SCREEN_POWER_SAFE) {
        if (c == KEY_ENTER || c == KEY_ESC || c == ' ')
            screen_mode = SCREEN_DESKTOP;
    }
}

static void screen_click(void)
{
    int mx = mouse_x, my = mouse_y;

    if (screen_mode == SCREEN_LOGIN) {
        AuthLayout a;
        auth_layout(&a, 0);
        if (point_in(a.ux, a.uy, a.uw, a.uh, mx, my)) {
            auth_focus = 0;
            return;
        }
        if (point_in(a.px, a.py, a.pw, a.ph, mx, my)) {
            auth_focus = 1;
            return;
        }
        if (point_in(a.bx, a.by, a.bw, a.bh, mx, my)) {
            attempt_login();
            return;
        }
        return;
    }

    if (screen_mode == SCREEN_LOCK) {
        AuthLayout a;
        auth_layout(&a, 1);
        if (point_in(a.px, a.py, a.pw, a.ph, mx, my))
            return;
        if (point_in(a.bx, a.by, a.bw, a.bh, mx, my)) {
            attempt_unlock();
            return;
        }
        return;
    }

    if (screen_mode == SCREEN_POWER_SAFE) {
        int x, y, w, h;
        power_card_rect(&x, &y, &w, &h);
        int bw = S(220), bh = S(38);
        int bx = x + (w - bw) / 2, by = y + h - S(58);
        if (point_in(bx, by, bw, bh, mx, my))
            screen_mode = SCREEN_DESKTOP;
    }
}

static void hover_refresh(void)
{
    nav_hover = -1;
    dock_hover = -1;
    close_hover = -1;
    min_hover = -1;
    resize_hover = -1;
    start_hover = -1;
    notif_hover = -1;

    int mx = mouse_x, my = mouse_y;

    if (screen_mode != SCREEN_DESKTOP) {
        shortcut_hover = 0;
        return;
    }

    if (start_open)
        start_hover = start_row_hit(mx, my);

    if (notif_open) {
        int nx, ny, nw, nh;
        notif_panel_rect(&nx, &ny, &nw, &nh);
        if (point_in(nx, ny, nw, nh, mx, my) && notif_count > 0) {
            int row = S(34);
            for (int i = 0; i < notif_count; i++) {
                int ry = ny + S(44) + i * row;
                if (point_in(nx + S(8), ry, nw - S(16), row - S(3), mx, my))
                    notif_hover = i;
            }
        }
    }

    for (int i = 0; i < 4; i++) {
        if (point_in(L.nav_x[i] - S(6), L.nav_y - S(6),
                     L.nav_size + S(12), L.nav_size + S(12), mx, my))
            nav_hover = i;
    }
    for (int i = 0; i < DOCK_APPS; i++) {
        if (point_in(L.dock_ix[i] - S(5), L.dock_iy - S(5),
                     L.dock_size + S(10), L.dock_size + S(10), mx, my))
            dock_hover = i;
    }

    shortcut_hover = 0;
    if (live_env) {
        int sx, sy, sw, sh;
        shortcut_rect(&sx, &sy, &sw, &sh);
        if (app_at(mx, my) < 0 && point_in(sx, sy, sw, sh, mx, my))
            shortcut_hover = 1;
    }

    int app = app_at(mx, my);
    if (app >= 0) {
        Window *w = &wins[app];
        if (point_in(w->x + w->w - S(40), w->y + S(14), S(20), S(20), mx, my))
            close_hover = app;
        if (point_in(w->x + w->w - S(70), w->y + S(14), S(20), S(20), mx, my))
            min_hover = app;
        if (point_in(w->x + w->w - S(18), w->y + w->h - S(18),
                     S(18), S(18), mx, my))
            resize_hover = app;
    }
}

static void handle_click(void)
{
    int mx = mouse_x, my = mouse_y;
    if (screen_mode != SCREEN_DESKTOP) {
        screen_click();
        return;
    }

    if (start_button_hit(mx, my)) {
        start_open = !start_open;
        notif_open = 0;
        start_sel = 0;
        return;
    }

    if (start_open) {
        int idx = start_row_hit(mx, my);
        if (idx >= 0) {
            start_activate(idx);
            return;
        }
        int sx, sy, sw, sh;
        start_rect(&sx, &sy, &sw, &sh);
        if (point_in(sx, sy, sw, sh, mx, my))
            return;
        start_open = 0;
    }

    if (notif_open) {
        int nx, ny, nw, nh;
        notif_panel_rect(&nx, &ny, &nw, &nh);
        if (point_in(nx, ny, nw, nh, mx, my)) {
            if (notif_count > 0) {
                int row = S(34);
                for (int i = 0; i < notif_count; i++) {
                    int ry = ny + S(44) + i * row;
                    if (point_in(nx + S(8), ry, nw - S(16),
                                 row - S(3), mx, my)) {
                        notifs[i].read = 1;
                        return;
                    }
                }
                int cy = ny + nh - S(30);
                const char *clear = "Clear all";
                int cw = tw(&g_font_ui13, clear) + S(18);
                int cx = nx + nw - cw - S(10);
                if (point_in(cx, cy - S(2), cw, S(22), mx, my)) {
                    notif_count = 0;
                    return;
                }
            }
            notif_hover = -1;
            return;
        }
        int bell_hit = point_in(L.nav_x[3] - S(6), L.nav_y - S(6),
                               L.nav_size + S(12), L.nav_size + S(12),
                               mx, my);
        notif_open = 0;
        if (bell_hit)
            return;
    }

    int under = app_at(mx, my);
    if (under != APP_BROWSER) {
        browser_focus_url = 0;
        browser_url_select = 0;
    }
    if (under != APP_SETTINGS)
        wifi_focus = 0;

    /* Windows, front to back. */
    for (int i = 0; i < APP_COUNT; i++) {
        int app = zorder[i];
        if (!window_visible(app)) continue;
        Window *w = &wins[app];
        if (!point_in(w->x, w->y, w->w, w->h, mx, my)) continue;

        if (point_in(w->x + w->w - S(40), w->y + S(14), S(20), S(20), mx, my)) {
            if (app == APP_INSTALLER && installer_installing()) {
                focus_app(app);
                return;
            }
            if (app >= APP_MOD0)
                rv_gui_slot_close(app - APP_MOD0);
            w->open = 0;
            w->minimized = 0;
            drag_app = -1;
            resize_app = -1;
            return;
        }
        if (point_in(w->x + w->w - S(70), w->y + S(14), S(20), S(20), mx, my)) {
            if (app == APP_INSTALLER && installer_installing()) {
                focus_app(app);
                return;
            }
            if (app >= APP_MOD0) {
                /* A module window has no dock icon to come back from, so
                   its minimize box closes it and the program gets the
                   close event. */
                rv_gui_slot_close(app - APP_MOD0);
                w->open = 0;
            } else {
                w->minimized = 1;
            }
            drag_app = -1;
            resize_app = -1;
            return;
        }
        /* The grip and the title bar belong to the frame, so they are hit
           first.  A module window used to hand every click to the program,
           title bar included, and so could not be dragged at all. */
        if (point_in(w->x + w->w - S(18), w->y + w->h - S(18),
                     S(18), S(18), mx, my)) {
            focus_app(app);
            resize_app = app;
            resize_w0 = w->w;
            resize_h0 = w->h;
            resize_mx0 = mx;
            resize_my0 = my;
            drag_app = -1;
            return;
        }
        if (my < w->y + S(52)) {
            focus_app(app);
            drag_app = app;
            drag_dx = mx - w->x;
            drag_dy = my - w->y;
            resize_app = -1;
            return;
        }
        if (app == APP_INSTALLER) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            if (app_installer_click(bx, by, bw, bh, mx, my)) {
                focus_app(app);
                return;
            }
        }
        if (app >= APP_MOD0) {
            focus_app(app);
            rv_gui_slot_click(app - APP_MOD0,
                              mx - (w->x + S(14)), my - (w->y + S(58)));
            return;
        }
        if (app == APP_FILES) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            if (app_files_click(bx, by, bw, bh, mx, my)) {
                focus_app(app);
                return;
            }
        }
        if (app == APP_BROWSER) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            if (app_browser_click(bx, by, bw, bh, mx, my)) {
                wifi_focus = 0;
                focus_app(app);
                return;
            }
        }
        if (app == APP_SETTINGS) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            browser_focus_url = 0;
            if (app_settings_click(bx, by, bw, bh, mx, my)) {
                focus_app(app);
                return;
            }
        }
        if (app == APP_DISPLAY) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            if (app_display_click(bx, by, bw, bh, mx, my)) {
                focus_app(app);
                return;
            }
        }
        if (app == APP_DOWNLOADS) {
            int bx = w->x + S(14), by = w->y + S(58);
            int bw = w->w - S(28), bh = w->h - S(72);
            if (app_downloads_click(bx, by, bw, bh, mx, my)) {
                focus_app(app);
                return;
            }
        }

        focus_app(app);
        return;
    }

    if (live_env) {
        int sx, sy, sw, sh;
        shortcut_rect(&sx, &sy, &sw, &sh);
        if (point_in(sx, sy, sw, sh, mx, my)) {
            inst_wipe_confirm = 0;
            toggle_app(APP_INSTALLER);
            return;
        }
    }

    for (int i = 0; i < 4; i++) {
        if (point_in(L.nav_x[i] - S(6), L.nav_y - S(6),
                     L.nav_size + S(12), L.nav_size + S(12), mx, my)) {
            start_open = 0;
            if (i == 0) {
                toggle_app(APP_AI);
            } else if (i == 1) {
                if (any_visible_window()) {
                    panels_hidden = 1;
                    for (int a = 0; a < APP_COUNT; a++)
                        if (wins[a].open) wins[a].minimized = 1;
                } else {
                    panels_hidden = 0;
                    for (int a = 0; a < APP_COUNT; a++)
                        if (wins[a].open) wins[a].minimized = 0;
                }
                drag_app = -1;
            } else if (i == 2) {
                toggle_app(APP_FILES);
            } else {
                notif_open = !notif_open;
            }
            return;
        }
    }

    for (int i = 0; i < DOCK_APPS; i++) {
        if (point_in(L.dock_ix[i] - S(5), L.dock_iy - S(5),
                     L.dock_size + S(10), L.dock_size + S(10), mx, my)) {
            toggle_app(i);
            return;
        }
    }

    if (point_in(L.card_x, L.card_y, L.card_w, L.card_h, mx, my)) {
        toggle_app(APP_SETTINGS);
        return;
    }

    (void)panels_hidden;
}

static int ui_keyboard(void)
{
    int c;
    int changed = 0;
    while ((c = kbd_getc()) != 0) {
        changed = 1;
        if (screen_mode != SCREEN_DESKTOP) {
            auth_key(c);
            continue;
        }
        if (c == KEY_F1) {
            start_open = !start_open;
            start_sel = 0;
            continue;
        }
        if (start_open) {
            if (c == KEY_ESC) {
                start_open = 0;
            } else if (c == KEY_UP) {
                start_sel = (start_sel + START_ENTRIES - 1) % START_ENTRIES;
            } else if (c == KEY_DOWN) {
                start_sel = (start_sel + 1) % START_ENTRIES;
            } else if (c == KEY_ENTER || c == ' ') {
                start_activate(start_sel);
            }
            continue;
        }
        if (zorder[0] >= APP_MOD0 && window_visible(zorder[0])) {
            rv_gui_slot_key(zorder[0] - APP_MOD0, c);
            continue;
        }
        if (window_visible(APP_INSTALLER) && zorder[0] == APP_INSTALLER &&
            inst_stage == 0) {
            inst_account_key(c);
            continue;
        }
        if (window_visible(APP_BROWSER) && zorder[0] == APP_BROWSER &&
            browser_focus_url) {
            if (c == '\n') {
                browser_focus_url = 0;
                browser_url_select = 0;
                browser_navigate(browser_url,
                                 wins[APP_BROWSER].w - S(28), 1);
            } else if (c == '\b') {
                browser_url_trim();
            } else if (c == KEY_ESC) {
                browser_focus_url = 0;
                browser_url_select = 0;
            } else if (c == 12) {
                /* Ctrl+L keeps the field focused */
            } else if (c >= 0x20 && c < 0x7F) {
                browser_url_append(c);
            }
            continue;
        }

        if (window_visible(APP_BROWSER) && zorder[0] == APP_BROWSER &&
            browser_field >= 0 && browser_html &&
            browser_field < html_page.field_count) {
            HtmlField *f = &html_page.fields[browser_field];
            int lim = (int)sizeof(f->value) - 1;
            if (c == '\n') {
                js_dom_submit(browser_field);
                browser_submit_field(browser_field);
            } else if (c == '\b') {
                if (f->len > 0) {
                    f->value[--f->len] = 0;
                    js_dom_input(browser_field, f->value);
                }
            } else if (c == KEY_ESC) {
                browser_field = -1;
            } else if (c == KEY_TAB) {
                /* the next field of the page, wrapping round */
                int n = html_page.field_count;
                if (n > 0) {
                    browser_field = (browser_field + 1) % n;
                    js_dom_click(browser_field);
                }
            } else if (c >= 0x20 && c < 0x7F) {
                if ((int)f->len < lim) {
                    f->value[f->len++] = (char)c;
                    f->value[f->len] = 0;
                    js_dom_input(browser_field, f->value);
                }
            }
            continue;
        }

        if (window_visible(APP_SETTINGS) && zorder[0] == APP_SETTINGS &&
            wifi_focus) {
            int n = (int)strlen(wifi_pass);
            if (c == '\n') {
                settings_connect();
            } else if (c == '\b') {
                if (n > 0) wifi_pass[n - 1] = 0;
            } else if (c == KEY_ESC) {
                wifi_focus = 0;
            } else if (c >= 0x20 && c < 0x7F && n < (int)sizeof(wifi_pass) - 1) {
                wifi_pass[n] = (char)c;
                wifi_pass[n + 1] = 0;
            }
            continue;
        }

        if (c == 12 && window_visible(APP_BROWSER) &&
            zorder[0] == APP_BROWSER) {
            browser_focus_url = 1;
            browser_url_select = 1;
            continue;
        }

        if (!window_visible(APP_BROWSER) || zorder[0] != APP_BROWSER)
            continue;

        switch (c) {
        case KEY_UP:    browser_scroll_step(-1); break;
        case KEY_DOWN:  browser_scroll_step(1); break;
        case KEY_PGUP:  browser_scroll_step(-(browser_visible_lines - 2)); break;
        case KEY_PGDN:  browser_scroll_step(browser_visible_lines - 2); break;
        case KEY_HOME:  browser_scroll = 0; break;
        case KEY_END:
            browser_scroll = browser_html ? browser_max_scroll
                                          : browser_line_count;
            break;
        case KEY_ESC:
            browser_focus_url = 0;
            browser_field = -1;
            break;
        case KEY_TAB:
            /* put the caret in the page's first field, for a keyboard-only
               way in and for a page whose field was not clicked */
            browser_field = (browser_html && html_page.field_count > 0) ? 0 : -1;
            break;
        default:
            if (c >= '1' && c <= '8')
                browser_goto_link(c - '1');
            break;
        }
    }
    return changed;
}

/* The PS/2 diagnostics banner appears only while no valid motion packet has
   been parsed, so a working pad never leaves it on screen.  It shows for 45 s,
   which is how a machine with a dead touchpad can report its state without
   being able to click System Info. */
static int input_diag_visible(void)
{
    return screen_mode == SCREEN_DESKTOP &&
           ui_now > 2500 && ui_now < 45000 &&
           !mouse_has_motion();
}

static int ui_update(void)
{
    static int diag_was_visible;
    static u32 diag_bytes, diag_packets;

    ui_now = timer_ms();

    if (ui_pending_url_set && !ui_busy) {
        char next[128];
        int k = 0;
        while (ui_pending_url[k] && k < (int)sizeof(next) - 1) {
            next[k] = ui_pending_url[k];
            k++;
        }
        next[k] = 0;
        ui_pending_url_set = 0;
        browser_navigate(next, wins[APP_BROWSER].w - S(28), 1);
    }
    if (!ui_busy && window_visible(APP_BROWSER) && js_reload_requested()) {
        int kind = js_reload_requested();
        js_clear_reload_request();
        char next[URL_MAX];
        const char *src = kind == 2 ? js_location_url() : browser_url;
        int k = 0;
        while (src && src[k] && k < URL_MAX - 1) { next[k] = src[k]; k++; }
        next[k] = 0;
        if (next[0])
            browser_navigate(next, wins[APP_BROWSER].w - S(28), 0);
    }
    int dirty = ui_keyboard();
    module_sync();
    module_poll();
    for (int i = 0; i < RV_GUI_WINS; i++)
        if (mod_pid[i] && window_visible(APP_MOD0 + i))
            dirty = 1;

    /* The diagnostics banner counts bytes and packets, so it needs a repaint
       whenever those change - but only while it is on screen.  Watching the
       counters unconditionally made every pointer packet mark the whole scene
       dirty, which defeated cursor compositing and made the desktop crawl
       whenever the mouse moved. */
    int diag_now = input_diag_visible();
    if (diag_now != diag_was_visible) {
        diag_was_visible = diag_now;
        diag_bytes = mouse_byte_count();
        diag_packets = mouse_packet_count();
        dirty = 1;
    } else if (diag_now &&
               (mouse_byte_count() != diag_bytes ||
                mouse_packet_count() != diag_packets)) {
        diag_bytes = mouse_byte_count();
        diag_packets = mouse_packet_count();
        dirty = 1;
    }

    if (installer_installing()) {
        installer_poll();
        dirty = 1;
    }
    if (installer.phase != inst_last_phase) {
        inst_last_phase = installer.phase;
        if (installer.phase == INSTALL_DONE) {
            live_env = !installed_marker();
            files_refresh();
            if (installer.boot_dev < 0)
                notif_push("Installation complete - boot the target disk",
                           C_GREEN);
            else if (installer.target == installer.boot_dev)
                notif_push("Installation complete - restart to sign in",
                           C_GREEN);
            else
                notif_push("Installation complete on the target disk",
                           C_GREEN);
        } else if (installer.phase == INSTALL_FAILED) {
            notif_push("Installation failed - check the installer log",
                       C_RED);
        }
        dirty = 1;
    }

    if (screen_mode == SCREEN_POWER) {
        dirty = 1;                  /* spinner */
        if (power_at && ui_now - power_at >= 750) {
            if (power_action)
                power_reboot();     /* never returns */
            power_shutdown();       /* returns only on failure */
            power_at = 0;
            screen_mode = SCREEN_POWER_SAFE;
        }
    }

    if (ui_now - last_rtc_ms >= 1000) {
        last_rtc_ms = ui_now;
        char before[8];
        memcpy(before, clock_text, sizeof(before));
        clock_update();
        if (memcmp(before, clock_text, sizeof(before)) != 0)
            dirty = 1;

        NetIf *eth = net_wired();
        if (eth && eth->up && eth->ip && !seen_eth) {
            seen_eth = 1;
            char text[72];
            int n = 0;
            const char *p = "Ethernet connected - ";
            while (*p && n < 71) text[n++] = *p++;
            const char *ip = net_ip_text(eth->ip);
            while (*ip && n < 71) text[n++] = *ip++;
            text[n] = 0;
            notif_push(text, C_TEAL);
            dirty = 1;
        }
        if (wifi_connected() && !seen_wifi) {
            seen_wifi = 1;
            char text[72];
            int n = 0;
            const char *p = "Wi-Fi connected - ";
            while (*p && n < 71) text[n++] = *p++;
            const char *ssid = wifi_ssid();
            while (*ssid && n < 71) text[n++] = *ssid++;
            text[n] = 0;
            notif_push(text, C_PURPLE);
            dirty = 1;
        }
    }

    int moved = mouse_x != last_mx || mouse_y != last_my;
    if (moved) {
        last_mx = mouse_x;
        last_my = mouse_y;
        cursor_pending = 1;
    }

    int old_nav = nav_hover, old_dock = dock_hover;
    int old_close = close_hover, old_min = min_hover;
    int old_resize = resize_hover;
    int old_start = start_hover, old_notif = notif_hover;
    hover_refresh();
    if (old_nav != nav_hover || old_dock != dock_hover ||
        old_close != close_hover || old_min != min_hover ||
        old_resize != resize_hover ||
        old_start != start_hover || old_notif != notif_hover)
        dirty = 1;

    if (drag_app >= 0 && screen_mode == SCREEN_DESKTOP) {
        if (mouse_buttons & 1) {
            Window *w = &wins[drag_app];
            w->x = iclamp(mouse_x - drag_dx, S(24) - w->w, screen_w - S(24));
            w->y = iclamp(mouse_y - drag_dy, S(10), screen_h - S(90));
            dirty = 1;
        } else {
            drag_app = -1;
        }
    }

    if (resize_app >= 0 && screen_mode == SCREEN_DESKTOP) {
        if (mouse_buttons & 1) {
            Window *w = &wins[resize_app];
            int mw, mh;
            min_window_size(resize_app, &mw, &mh);
            int nw = resize_w0 + (mouse_x - resize_mx0);
            int nh = resize_h0 + (mouse_y - resize_my0);
            w->w = iclamp(nw, mw, imax(mw, screen_w - S(24)));
            w->h = iclamp(nh, mh, imax(mh, screen_h - S(88)));
            if (resize_app >= APP_MOD0) {
                int slot = resize_app - APP_MOD0;
                int cw = w->w - S(28);
                int ch = w->h - S(72);
                int scale = ui_scale > 0 ? ui_scale : 100;
                mod_w[slot] = cw * 100 / scale;
                mod_h[slot] = ch * 100 / scale;
                rv_gui_slot_resize(slot, mod_w[slot], mod_h[slot]);
            }
            dirty = 1;
        } else {
            resize_app = -1;
        }
    }

    if (mouse_clicked_left) {
        mouse_clicked_left = 0;
        handle_click();
        dirty = 1;
    }

    for (int i = 0; i < APP_COUNT; i++) {
        if (wins[i].open && ui_now - wins[i].open_time < 200)
            dirty = 1;
    }

    if (window_visible(APP_BROWSER) && ui_now - last_anim_ms >= 250) {
        last_anim_ms = ui_now;
        dirty = 1;
    }

    if ((screen_mode == SCREEN_LOGIN || screen_mode == SCREEN_LOCK) &&
        ui_now - last_anim_ms >= 420) {
        last_anim_ms = ui_now;
        dirty = 1;
    }

    int toasting = toast_active();
    static int toast_was_active;
    if (toasting || toast_was_active) {
        if (ui_now - last_anim_ms >= 250) {
            last_anim_ms = ui_now;
            dirty = 1;
        }
    }
    toast_was_active = toasting;

    if (dirty)
        scene_pending = 1;
    if (scene_pending)
        return UI_DIRTY_SCENE;
    if (cursor_pending)
        return cursor_composited ? UI_DIRTY_CURSOR : UI_DIRTY_SCENE;
    return UI_DIRTY_NONE;
}

/* ------------------------------------------------------------------------- */
/*  Frame                                                                     */
/* ------------------------------------------------------------------------- */
static void draw_input_diag(void)
{
    if (!input_diag_visible())
        return;

    int w = S(560);
    int h = S(64);
    int x = (screen_w - w) / 2;
    int y = S(18);

    gfx_shadow_round(x, y + S(3), w, h, S(14), S(10), 0x050B18, 70);
    gfx_panel(x, y, w, h, S(14), C_PANEL, 244, 0xFFFFFF, 190);
    gfx_fill_round(x + S(12), y + S(12), S(4), h - S(24), S(2),
                   C_ACCENT, 240);
    text_at(&g_font_ui15sb, x + S(26), y + S(25),
            "PS/2 input diagnostics", C_INK, 245);
    text_fit(&g_font_ui13, x + S(26), y + S(45), mouse_status(),
             w - S(40), 0x4A5670, 235);
}

void ui_display_changed(void)
{
    /* The framebuffer was re-pointed by the new mode: nothing on screen is
       valid any more, so drop the cursor save-under, rebuild the layout for
       the new size and repaint in full. */
    cursor_saved = 0;
    mouse_init((int)gfx.width / 2, (int)gfx.height / 2,
               (int)gfx.width - 1, (int)gfx.height - 1);
    layout_rebuild();
    for (int i = 0; i < APP_COUNT; i++) {
        if (!wins[i].open)
            continue;
        if (i >= APP_MOD0) {
            /* A module window keeps the size the program drew at, laid out
               again in the new display scale. */
            int slot = i - APP_MOD0;
            if (mod_w[slot] > 0 && mod_h[slot] > 0) {
                wins[i].w = S(mod_w[slot]) + S(28);
                wins[i].h = S(mod_h[slot]) + S(72);
                if (wins[i].w > screen_w - S(40))
                    wins[i].w = screen_w - S(40);
                if (wins[i].h > screen_h - S(80))
                    wins[i].h = screen_h - S(80);
            }
            module_window_place(slot);
            continue;
        }
        window_defaults(i);
        wins[i].open = 1;
        wins[i].minimized = 0;
    }
    scene_pending = 1;
}

void ui_render(void)
{
    /* Remove the pointer before repainting so its save-under buffer never
       outlives the pixels it belongs to. */
    draw_cursor_hide();

    if (screen_mode == SCREEN_LOGIN) {
        draw_login_screen();
        draw_cursor();
        return;
    }
    if (screen_mode == SCREEN_LOCK) {
        draw_lock_screen();
        draw_cursor();
        return;
    }
    if (screen_mode == SCREEN_POWER || screen_mode == SCREEN_POWER_SAFE) {
        draw_power_screen();
        draw_cursor();
        return;
    }

    gfx_copy_wallpaper();
    draw_shortcut();

    for (int i = APP_COUNT - 1; i >= 0; i--)
        draw_window(zorder[i]);

    draw_notifications();
    draw_start_menu();
    draw_pill();
    draw_dock();
    draw_card();
    draw_toasts();
    draw_input_diag();
    draw_cursor();
}

/* Called from the network stack while a request is in flight, and from the
   module loader while an RVEX program runs.  Input is handled here too, so a
   long operation no longer looks like a frozen machine: the pointer moves,
   windows drag, the dock and the start menu work.  Actions that would start
   another load or another program are deferred (see ui_busy). */
void ui_pump(void)
{
    if (ui_pump_depth)
        return;                 /* already pumping: never recurse */
    if (!ui_started)
        return;                 /* boot-time module load: desktop not up */
    ui_pump_depth++;
    ui_busy = 1;

    mouse_poll();
    ui_now = timer_ms();
    (void)ui_update();

    /* Let background processes run while a module or a page keeps the
       desktop busy.  proc_poll() refuses to recurse. */
    proc_poll();
    js_pump();

    ui_render();
    gfx_present();
    scene_pending = 0;
    cursor_pending = 0;

    ui_busy = 0;
    ui_pump_depth--;
}

void ui_run(void)
{
    static u64 net_next_ms;
    net_set_wait_hook(ui_pump);
    for (;;) {
        mouse_poll();
        ui_now = timer_ms();

        /* Drain the NIC rings and let the DHCP retry state machine run.  This
           never blocks: one packet burst and at most one DHCP frame per
           multi-second timer, so the pointer is unaffected. */
        if (ui_now >= net_next_ms) {
            net_next_ms = ui_now + 8;
            net_service();
        }

        /* Resume cooperative processes: one pass, each runnable process
           until it yields or sleeps.  No timer interrupt is involved. */
        proc_poll();

        /* Page timers and WebSocket traffic.  The socket is polled, so this
           never blocks the pointer. */
        js_pump();

        int dirty = ui_update();

        /* USB servicing - including a port scan, which resets ports and can
           take hundreds of milliseconds - runs only while the desktop has
           nothing to draw, so it can never delay the pointer. */
        usb_poll(dirty == UI_DIRTY_NONE);

        if (dirty == UI_DIRTY_SCENE) {
            ui_render();
            gfx_present();
            scene_pending = 0;
            cursor_pending = 0;
        } else if (dirty == UI_DIRTY_CURSOR) {
            /* Pointer-only update: restore the pixels under the old cursor,
               draw the new one, and post just those two small rectangles. */
            int ox = cursor_sx, oy = cursor_sy;
            int ow = cursor_sw, oh = cursor_sh;
            int had_old = cursor_saved;

            gfx_reset_clip();
            draw_cursor_hide();
            draw_cursor();

            int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
            if (had_old && ow > 0 && oh > 0) {
                x0 = ox;
                y0 = oy;
                x1 = ox + ow;
                y1 = oy + oh;
            }
            if (cursor_saved && cursor_sw > 0 && cursor_sh > 0) {
                if (x1 == x0 && y1 == y0) {
                    x0 = cursor_sx;
                    y0 = cursor_sy;
                    x1 = x0 + cursor_sw;
                    y1 = y0 + cursor_sh;
                } else {
                    if (cursor_sx < x0) x0 = cursor_sx;
                    if (cursor_sy < y0) y0 = cursor_sy;
                    if (cursor_sx + cursor_sw > x1) x1 = cursor_sx + cursor_sw;
                    if (cursor_sy + cursor_sh > y1) y1 = cursor_sy + cursor_sh;
                }
            }
            if (x1 > x0 && y1 > y0)
                gfx_present_rect(x0, y0, x1 - x0, y1 - y0);

            cursor_pending = 0;
        } else {
            __asm__ volatile ("pause");
        }
    }
}

#ifndef RVOS_UI_H
#define RVOS_UI_H

void ui_init(void);
void ui_render(void);
void ui_run(void) __attribute__((noreturn));

/* Called after the framebuffer mode changes: recompute the layout, re-place
   the windows for the new screen size and repaint from scratch. */
void ui_display_changed(void);

/* Pump input and painting while a long operation runs (page load, RVEX
   module).  Safe to call in a loop; re-entrant calls return at once. */
void ui_pump(void);

/* Module window (see rvgui.h): open and focus a program window of the asked
   size, and repaint after the frame list changes. */
void ui_module_window(const char *title, int w, int h);
void ui_module_refresh(void);

#endif

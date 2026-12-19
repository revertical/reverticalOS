#ifndef RVOS_RECAPTCHA_H
#define RVOS_RECAPTCHA_H

#include "types.h"

/* Native reCAPTCHA v2 client used by the browser's grecaptcha host.
 *
 * Google's checkbox widget runs inside an iframe and its real runtime needs
 * APIs this browser does not have.  The engine implements the same anchor /
 * reload / payload / replaceimage / userverify conversation directly over
 * the browser's HTTP stack, decodes the challenge image into a local buffer
 * and paints the image grid on top of the page.  The user still has to pick
 * the tiles and press Verify; the resulting uvresp token is genuine. */

/* Register the JS hook called when a verification succeeds. */
void recaptcha_set_notify(void (*fn)(void));

/* Forget everything, including the widget configuration (page navigation). */
void recaptcha_reset(void);

/* Clear an in-flight challenge and its token, keeping the widget config. */
void recaptcha_reset_challenge(void);

/* Remember the widget's site key, page URL and theme. */
void recaptcha_configure(const char *sitekey, const char *page_url, int dark);

/* Start the anchor/reload/payload flow.  Returns 1 when a challenge is up. */
int  recaptcha_begin(void);

/* 1 while the image challenge is on screen. */
int  recaptcha_active(void);

/* The genuine uvresp token from the last successful verification. */
const char *recaptcha_token(void);

/* Draw the challenge modal over a browser content rect. */
void recaptcha_paint(int x, int y, int w, int h, int scale);

/* Handle a click in screen coordinates over the same rect.  Returns 1 when
   the modal is active and consumed the click. */
int  recaptcha_click(int x, int y, int w, int h, int mx, int my, int scale);

#endif

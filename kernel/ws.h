#ifndef RVOS_WS_H
#define RVOS_WS_H

#include "types.h"

/* A WebSocket client over the kernel's TCP/TLS stack.
 *
 * One connection at a time, which matches the single module arena and the
 * single TLS session in net.c.  ws:// uses plain TCP, wss:// uses the same
 * TLS 1.2 client the browser uses.  No certificate validation, exactly like
 * the HTTPS path: this protects bytes on the wire, not against an attacker
 * who can intercept the connection.
 *
 * Frames are masked as RFC 6455 requires of clients; ping is answered with
 * pong; close and text/binary frames are surfaced to the caller.
 */

enum {
    WS_STATE_CLOSED = 0,
    WS_STATE_CONNECTING,
    WS_STATE_OPEN,
    WS_STATE_CLOSING
};

enum {
    WS_EVENT_NONE = 0,
    WS_EVENT_OPEN,
    WS_EVENT_TEXT,
    WS_EVENT_BINARY,
    WS_EVENT_CLOSE,
    WS_EVENT_ERROR
};

/* Start a connection.  Returns 0 when the handshake completed, -1 on error;
   ws_error() then describes it.  Host names are resolved through the normal
   resolver, so this blocks while the network is used. */
int  ws_open(const char *url);
int  ws_send_text(const char *data, int len);
int  ws_send_binary(const void *data, int len);
void ws_close(void);
int  ws_state(void);
int  ws_pending(void);
/* Next queued event: fills buf/len for text and binary frames. */
int  ws_event(char *buf, int max, int *len);
const char *ws_error(void);
const char *ws_url(void);

#endif

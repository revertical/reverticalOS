/* A WebSocket (RFC 6455) client for the kernel.
 *
 * One connection at a time.  The transport is net_stream_open(), so ws://
 * runs over plain TCP and wss:// over the same TLS 1.2 client the browser
 * uses.  The handshake is blocking, exactly like an HTTP request; after it
 * the socket is driven by ws_event() from the desktop loop, which ingests
 * whatever bytes have arrived and turns complete frames into events.
 */

#include "ws.h"
#include "net.h"
#include "timer.h"
#include "string.h"
#include "sha1.h"

#define WS_MSG_MAX   1024
#define WS_RX_MAX    4096
#define WS_EVENTS    8

typedef struct {
    int type;
    int len;
    u8  data[WS_MSG_MAX];
} WsEvent;

static struct {
    int state;
    int secure;
    u16 port;
    char host[64];
    char path[160];
    char url[192];
    char error[96];

    u8  rx[WS_RX_MAX];
    int rxlen;

    WsEvent ev[WS_EVENTS];
    int head, tail;

    u32 seed;
    int close_sent;
} ws;

/* ------------------------------------------------------------------------- */
/*  Helpers                                                                  */
/* ------------------------------------------------------------------------- */
static void ws_set_error(const char *msg)
{
    int n = 0;
    if (!msg)
        msg = "";
    while (msg[n] && n < (int)sizeof(ws.error) - 1) {
        ws.error[n] = msg[n];
        n++;
    }
    ws.error[n] = 0;
}

const char *ws_error(void)
{
    return ws.error[0] ? ws.error : "no error";
}

const char *ws_url(void)
{
    return ws.url;
}

int ws_state(void)
{
    return ws.state;
}

static u32 ws_rand(void)
{
    ws.seed = ws.seed * 1664525u + 1013904223u;
    return ws.seed;
}

static int b64_encode(const u8 *in, int n, char *out, int max)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0;
    for (int i = 0; i < n; i += 3) {
        u32 v = (u32)in[i] << 16;
        if (i + 1 < n) v |= (u32)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        if (o + 4 >= max)
            break;
        out[o++] = tbl[(v >> 18) & 63];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? tbl[v & 63] : '=';
    }
    out[o] = 0;
    return o;
}

static int ci_prefix(const char *s, const char *p)
{
    while (*p) {
        char a = *s++, b = *p++;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b)
            return 0;
    }
    return 1;
}

static int ci_find(const char *hay, const char *needle)
{
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (needle[k]) {
            char a = hay[i + k], b = needle[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (!a || a != b)
                break;
            k++;
        }
        if (!needle[k])
            return i;
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/*  Events                                                                   */
/* ------------------------------------------------------------------------- */
static void ev_push(int type, const u8 *data, int len)
{
    int next = (ws.tail + 1) % WS_EVENTS;
    if (next == ws.head) {
        /* The consumer is behind; drop the oldest message rather than the
           connection. */
        ws.head = (ws.head + 1) % WS_EVENTS;
    }
    WsEvent *e = &ws.ev[ws.tail];
    e->type = type;
    if (!data)
        len = 0;
    if (len > WS_MSG_MAX)
        len = WS_MSG_MAX;
    if (len > 0)
        memcpy(e->data, data, (size_t)len);
    e->len = len;
    ws.tail = next;
}

static void ws_send_frame(int opcode, const u8 *data, int len)
{
    u8 frame[14 + WS_MSG_MAX];
    int h = 0;
    frame[h++] = (u8)(0x80 | (opcode & 0x0F));
    if (len < 126) {
        frame[h++] = (u8)(0x80 | len);
    } else if (len < 65536) {
        frame[h++] = (u8)(0x80 | 126);
        frame[h++] = (u8)(len >> 8);
        frame[h++] = (u8)(len & 0xFF);
    } else {
        frame[h++] = (u8)(0x80 | 127);
        for (int i = 7; i >= 0; i--)
            frame[h++] = (u8)(i >= 4 ? 0 : ((u64)len >> (i * 8)) & 0xFF);
    }
    u8 mask[4];
    u32 m = ws_rand();
    mask[0] = (u8)(m >> 24);
    mask[1] = (u8)(m >> 16);
    mask[2] = (u8)(m >> 8);
    mask[3] = (u8)m;
    for (int i = 0; i < 4; i++)
        frame[h++] = mask[i];
    for (int i = 0; i < len; i++)
        frame[h++] = data ? (u8)(data[i] ^ mask[i & 3]) : 0;
    net_stream_send(frame, h);
}

void ws_close(void)
{
    if (ws.state == WS_STATE_OPEN && !ws.close_sent) {
        u8 code[2];
        code[0] = 0x03;
        code[1] = 0xE8;              /* 1000, normal closure */
        ws_send_frame(0x08, code, 2);
        ws.close_sent = 1;
    }
    net_stream_close();
    ws.state = WS_STATE_CLOSED;
    ws.rxlen = 0;
}

/* ------------------------------------------------------------------------- */
/*  Frame parsing                                                            */
/* ------------------------------------------------------------------------- */
static void ws_parse(void)
{
    for (;;) {
        if (ws.rxlen < 2)
            return;

        int fin = ws.rx[0] & 0x80;
        int opcode = ws.rx[0] & 0x0F;
        int masked = ws.rx[1] & 0x80;
        u32 len = ws.rx[1] & 0x7F;
        int pos = 2;

        if (len == 126) {
            if (ws.rxlen < 4)
                return;
            len = ((u32)ws.rx[2] << 8) | ws.rx[3];
            pos = 4;
        } else if (len == 127) {
            if (ws.rxlen < 10)
                return;
            len = 0;
            for (int i = 0; i < 8; i++)
                len = (len << 8) | ws.rx[2 + i];
            pos = 10;
        }

        u8 mask[4] = {0, 0, 0, 0};
        if (masked) {
            if (ws.rxlen < pos + 4)
                return;
            for (int i = 0; i < 4; i++)
                mask[i] = ws.rx[pos + i];
            pos += 4;
        }

        if (len > (u32)WS_MSG_MAX - 1) {
            /* A frame larger than the event buffer: report it as an error
               rather than desynchronising the stream. */
            ws_set_error("frame is too large");
            ev_push(WS_EVENT_ERROR, 0, 0);
            ws_close();
            return;
        }
        if (ws.rxlen < pos + (int)len)
            return;                  /* wait for the rest of the frame */

        u8 payload[WS_MSG_MAX];
        for (u32 i = 0; i < len; i++)
            payload[i] = masked ? (u8)(ws.rx[pos + i] ^ mask[i & 3])
                                : ws.rx[pos + i];

        int used = pos + (int)len;
        memmove(ws.rx, ws.rx + used, (size_t)(ws.rxlen - used));
        ws.rxlen -= used;

        (void)fin;
        if (opcode == 0x01) {
            ev_push(WS_EVENT_TEXT, payload, (int)len);
        } else if (opcode == 0x02) {
            ev_push(WS_EVENT_BINARY, payload, (int)len);
        } else if (opcode == 0x09) {
            ws_send_frame(0x0A, payload, (int)len);   /* pong */
        } else if (opcode == 0x0A) {
            /* unsolicited pong: ignore */
        } else if (opcode == 0x08) {
            if (!ws.close_sent) {
                ws_send_frame(0x08, payload, (int)len < 2 ? (int)len : 2);
                ws.close_sent = 1;
            }
            ev_push(WS_EVENT_CLOSE, 0, 0);
            net_stream_close();
            ws.state = WS_STATE_CLOSED;
            return;
        } else if (opcode == 0x00) {
            /* Continuation frames are treated as part of the current
               message; the browser examples send single-frame messages. */
            ev_push(WS_EVENT_TEXT, payload, (int)len);
        }
    }
}

int ws_pending(void)
{
    return (ws.tail - ws.head + WS_EVENTS) % WS_EVENTS;
}

/* Move whatever the stack has into the frame parser.  Returns 1 when at
   least one event was produced. */
static int ws_ingest(void)
{
    if (ws.state == WS_STATE_CLOSED)
        return 0;

    int before = ws_pending();

    net_poll();
    for (;;) {
        if (ws.rxlen >= WS_RX_MAX) {
            ws_set_error("receive buffer is full");
            ev_push(WS_EVENT_ERROR, 0, 0);
            ws_close();
            return 1;
        }
        int n = net_stream_read(ws.rx + ws.rxlen, WS_RX_MAX - ws.rxlen);
        if (n <= 0)
            break;
        ws.rxlen += n;
        ws_parse();
        if (ws.state == WS_STATE_CLOSED)
            return 1;
    }

    if (ws.state != WS_STATE_CLOSED && !net_stream_alive()) {
        ev_push(WS_EVENT_CLOSE, 0, 0);
        net_stream_close();
        ws.state = WS_STATE_CLOSED;
    } else if (ws.state != WS_STATE_CLOSED && net_stream_pending() <= 0 &&
               !net_stream_alive()) {
        ev_push(WS_EVENT_CLOSE, 0, 0);
        ws.state = WS_STATE_CLOSED;
    }

    return ws_pending() != before;
}

int ws_event(char *buf, int max, int *len)
{
    ws_ingest();
    if (len)
        *len = 0;
    if (ws.head == ws.tail)
        return WS_EVENT_NONE;

    WsEvent *e = &ws.ev[ws.head];
    ws.head = (ws.head + 1) % WS_EVENTS;

    if ((e->type == WS_EVENT_TEXT || e->type == WS_EVENT_BINARY) && buf &&
        max > 0) {
        int n = e->len < max - 1 ? e->len : max - 1;
        for (int i = 0; i < n; i++)
            buf[i] = (char)e->data[i];
        buf[n] = 0;
        if (len)
            *len = n;
    } else if (len && (e->type == WS_EVENT_TEXT || e->type == WS_EVENT_BINARY)) {
        if (len)
            *len = e->len;
    }
    return e->type;
}

int ws_send_text(const char *data, int len)
{
    if (ws.state != WS_STATE_OPEN)
        return -1;
    if (len < 0)
        len = (int)strlen(data);
    if (len > WS_MSG_MAX)
        len = WS_MSG_MAX;
    ws_send_frame(0x01, (const u8 *)data, len);
    return 0;
}

int ws_send_binary(const void *data, int len)
{
    if (ws.state != WS_STATE_OPEN || len < 0)
        return -1;
    if (len > WS_MSG_MAX)
        len = WS_MSG_MAX;
    ws_send_frame(0x02, (const u8 *)data, len);
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Handshake                                                                */
/* ------------------------------------------------------------------------- */
static int ws_parse_url(const char *url)
{
    const char *p = url;
    ws.secure = 0;
    ws.port = 80;
    if (ci_prefix(p, "wss://")) {
        ws.secure = 1;
        ws.port = 443;
        p += 6;
    } else if (ci_prefix(p, "ws://")) {
        p += 5;
    } else {
        ws_set_error("only ws:// and wss:// are supported");
        return -1;
    }

    int n = 0;
    while (p[n] && p[n] != ':' && p[n] != '/' && n < (int)sizeof(ws.host) - 1) {
        ws.host[n] = p[n];
        n++;
    }
    ws.host[n] = 0;
    if (!ws.host[0]) {
        ws_set_error("the address has no host");
        return -1;
    }
    p += n;

    if (*p == ':') {
        p++;
        u32 port = 0;
        while (*p >= '0' && *p <= '9') {
            port = port * 10 + (u32)(*p - '0');
            p++;
        }
        if (port == 0 || port > 65535) {
            ws_set_error("bad port");
            return -1;
        }
        ws.port = (u16)port;
    }

    if (*p == '/') {
        n = 0;
        while (p[n] && n < (int)sizeof(ws.path) - 1) {
            ws.path[n] = p[n];
            n++;
        }
        ws.path[n] = 0;
    } else {
        ws.path[0] = '/';
        ws.path[1] = 0;
    }
    return 0;
}

/* SHA-1(key + GUID), base64: the value the server must echo back. */
static void ws_accept_key(const char *key, char *out, int max)
{
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    Sha1 c;
    u8 digest[20];
    char buf[64];
    int n = 0;
    while (key[n] && n < (int)sizeof(buf) - 1) {
        buf[n] = key[n];
        n++;
    }
    sha1_init(&c);
    sha1_update(&c, buf, (u32)n);
    sha1_update(&c, guid, (u32)(sizeof(guid) - 1));
    sha1_final(&c, digest);
    b64_encode(digest, 20, out, max);
}

int ws_open(const char *url)
{
    ws_close();
    ws.head = ws.tail = 0;
    ws.rxlen = 0;
    ws.close_sent = 0;
    ws.seed = (u32)timer_ms() ^ 0x9E3779B9u;
    ws_set_error("");
    ws.state = WS_STATE_CLOSED;

    if (!url || !url[0])
        return -1;
    int un = 0;
    while (url[un] && un < (int)sizeof(ws.url) - 1) {
        ws.url[un] = url[un];
        un++;
    }
    ws.url[un] = 0;

    if (ws_parse_url(url) < 0)
        return -1;

    ws.state = WS_STATE_CONNECTING;
    if (net_stream_open(ws.host, ws.port, ws.secure, 6000) != 0) {
        ws_set_error(net_stream_error());
        ws.state = WS_STATE_CLOSED;
        ev_push(WS_EVENT_ERROR, 0, 0);
        return -1;
    }

    u8 rnd[16];
    for (int i = 0; i < 16; i++)
        rnd[i] = (u8)ws_rand();
    char key[32];
    b64_encode(rnd, 16, key, sizeof(key));

    char req[512];
    int n = 0;
    const char *parts[] = {
        "GET ", ws.path, " HTTP/1.1\r\nHost: ", ws.host,
        ws.port == (ws.secure ? 443 : 80) ? "" : "",
    };
    for (int i = 0; i < 5; i++) {
        const char *s = parts[i];
        while (*s && n < (int)sizeof(req) - 1)
            req[n++] = *s++;
    }
    /* Host header with a non-default port, written out explicitly. */
    if (ws.port != (ws.secure ? 443 : 80)) {
        const char *s = ":";
        while (*s) req[n++] = *s++;
        char num[8];
        int k = 0;
        u16 p = ws.port;
        char rev[8];
        int rn = 0;
        while (p) { rev[rn++] = (char)('0' + p % 10); p /= 10; }
        while (rn) num[k++] = rev[--rn];
        num[k] = 0;
        for (int i = 0; i < k; i++)
            req[n++] = num[i];
    }
    const char *tail[] = {
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
        "Sec-WebSocket-Key: ", key,
        "\r\nSec-WebSocket-Version: 13\r\n\r\n",
    };
    for (int i = 0; i < 3; i++) {
        const char *s = tail[i];
        while (*s && n < (int)sizeof(req) - 1)
            req[n++] = *s++;
    }
    req[n] = 0;

    if (net_stream_send(req, n) != 0) {
        ws_set_error("could not send the handshake");
        ws_close();
        ev_push(WS_EVENT_ERROR, 0, 0);
        return -1;
    }

    /* Read the response head.  A 101 is small (a few hundred bytes), so a
       fixed buffer is enough; anything beyond it is frame data. */
    char resp[1024];
    int rlen = 0;
    u64 deadline = timer_ms() + 6000;
    while (timer_ms() < deadline) {
        for (int i = 0; i + 3 < rlen; i++) {
            if (resp[i] == '\r' && resp[i + 1] == '\n' &&
                resp[i + 2] == '\r' && resp[i + 3] == '\n') {
                resp[rlen] = 0;
                goto have_head;
            }
        }
        if (rlen >= (int)sizeof(resp) - 1) {
            ws_set_error("handshake response is too large");
            ws_close();
            ev_push(WS_EVENT_ERROR, 0, 0);
            return -1;
        }
        net_poll();
        int got = net_stream_read(resp + rlen, (int)sizeof(resp) - 1 - rlen);
        if (got < 0)
            break;
        if (got == 0) {
            net_service();
            continue;
        }
        rlen += got;
    }
    ws_set_error("no handshake response");
    ws_close();
    ev_push(WS_EVENT_ERROR, 0, 0);
    return -1;

have_head:
    if (!ci_prefix(resp, "HTTP/1.1 101") && !ci_prefix(resp, "HTTP/1.0 101")) {
        ws_set_error("the server refused the upgrade");
        ws_close();
        ev_push(WS_EVENT_ERROR, 0, 0);
        return -1;
    }

    int at = ci_find(resp, "sec-websocket-accept:");
    if (at >= 0) {
        char want[40];
        ws_accept_key(key, want, sizeof(want));
        const char *v = resp + at + 21;
        while (*v == ' ' || *v == '\t')
            v++;
        int k = 0;
        while (v[k] && v[k] != '\r' && v[k] != '\n' && k < 39)
            k++;
        char got[40];
        for (int i = 0; i < k; i++)
            got[i] = v[i];
        got[k] = 0;
        if (strcmp(got, want) != 0) {
            ws_set_error("the server sent a bad accept key");
            ws_close();
            ev_push(WS_EVENT_ERROR, 0, 0);
            return -1;
        }
    }

    /* Anything after the headers is frame data already. */
    int head_len = 0;
    for (int i = 0; i + 3 < rlen; i++) {
        if (resp[i] == '\r' && resp[i + 1] == '\n' &&
            resp[i + 2] == '\r' && resp[i + 3] == '\n') {
            head_len = i + 4;
            break;
        }
    }
    int rest = rlen - head_len;
    if (rest > 0 && rest <= WS_RX_MAX) {
        memcpy(ws.rx, resp + head_len, (size_t)rest);
        ws.rxlen = rest;
    }

    ws.state = WS_STATE_OPEN;
    ws_set_error("");
    ev_push(WS_EVENT_OPEN, 0, 0);
    ws_parse();
    return 0;
}

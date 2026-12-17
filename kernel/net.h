#ifndef RVOS_NET_H
#define RVOS_NET_H

/* A normal desktop browser identity: services such as Nysara's human gate
   refuse clients whose User-Agent does not start with "Mozilla/". */
#define RV_HTTP_USER_AGENT \
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 " \
    "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"

#include "types.h"

#define NET_MAX_IFS 4

typedef struct NetIf NetIf;

struct NetIf {
    char name[8];
    u8 mac[6];
    u8 up;
    u8 link;                /* carrier/link state reported by the driver */
    u8 dhcp_done;
    u32 ip, mask, gw, dns;
    int (*send)(NetIf *ifp, const void *frame, u32 len);
    NetIf *peer;            /* simulated link: frames go straight to peer */
    void *priv;
    u32 tx_frames, rx_frames;
};

/* One HTTP/1.1 request.  Method and path are sent verbatim, extra headers is
   a list of CRLF-terminated lines (or NULL) and body may be NULL. */
typedef struct {
    const char *method;
    const char *host;
    const char *path;
    const char *headers;
    const u8   *body;
    u32         body_len;
    char       *out;
    int         max;
    int         timeout_ms;
} HttpRequest;

void   net_init(void);
void   net_poll(void);
int    net_ready(void);
NetIf *net_if_at(int index);
int    net_if_count(void);
NetIf *net_if_by_name(const char *name);
NetIf *net_wired(void);
NetIf *net_wifi(void);
void   net_register(NetIf *ifp);
void   netif_input(NetIf *ifp, const void *frame, u32 len);

int    net_link_up(void);
int    net_dhcp(NetIf *ifp, u32 timeout_ms);
u32    net_resolve(NetIf *ifp, const char *host, int timeout_ms);
int    net_ping(NetIf *ifp, u32 host, int timeout_ms);
int    net_http_get(NetIf *ifp, u32 host, const char *hostname,
                    const char *path, char *out, int max, int timeout_ms);
int    net_http_request(NetIf *ifp, u32 host, u16 port,
                        const HttpRequest *req, int *status);
/* Paint callback used while a request is in flight. */
void   net_set_wait_hook(void (*fn)(void));

/* The DNS server the last lookup asked. */
u32    net_dns_server(void);

/* The resolver asked first: Cloudflare, 1.1.1.1. */
u32    net_dns_preferred(void);

/* Why the last net_http_url() request failed, e.g. "google.com:80
   142.250.0.1 connection reset".  Empty when nothing has failed. */
const char *net_http_trace(void);

int    net_http_url(const char *url, char *out, int max, char *err, int errlen,
                    int timeout_ms);
/* Binary fetch (images, fonts, downloads): same redirect and TLS handling as
   net_http_url, but the body may contain NUL bytes.  Returns the length. */
int    net_http_fetch(const char *url, u8 *out, int max, int timeout_ms,
                      char *err, int errlen);
/* Content-Type of the most recent response, e.g. "image/png". */
const char *net_http_content_type(void);
int    net_http_url_ex(const char *url, const HttpRequest *req,
                       char *err, int errlen);
int    net_http_post(const char *url, const char *content_type,
                     const char *body, char *out, int max,
                     char *err, int errlen, int timeout_ms);
/* Browser-style request with redirect following and final status code. */
int    net_http_request_url(const char *url, const HttpRequest *req,
                            int *status_out, char *err, int errlen);
const char *net_http_set_cookie(void);
/* Same, with an optional bearer token sent as "Authorization: Bearer <token>". */
int    net_http_post_auth(const char *url, const char *content_type,
                          const char *bearer, const char *body,
                          char *out, int max, char *err, int errlen,
                          int timeout_ms);

/* A raw byte stream over TCP or TLS, used by the WebSocket client.  One
   stream at a time: the TLS session and the receive buffers are static.
   Reads never block: 0 means "nothing yet", -1 means closed or failed. */
int  net_stream_open(const char *host, u16 port, int secure, int timeout_ms);
int  net_stream_send(const void *data, int len);
int  net_stream_read(void *dst, int max);
int  net_stream_pending(void);
int  net_stream_alive(void);
void net_stream_close(void);
const char *net_stream_error(void);

const char *net_ip_text(u32 ip);
const char *net_link_text(void);
int    net_service(void);
const char *net_status_line(void);
int    net_wifi_site(const char *path, char *out, int max);

int    net_pending_packets(void);

#endif

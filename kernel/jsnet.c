/* Host bridge between the JavaScript fetch() builtin and the kernel HTTP
   client.  Kept in its own translation unit so the host-side JS tests can
   substitute a deterministic stub without pulling in the TCP/TLS stack. */

#include "types.h"
#include "js.h"
#include "net.h"
#include "string.h"

static char jsn_hdr[4608];

int js_net_http_impl(const char *method, const char *url,
                     const char *headers, const char *body,
                     char *out, int max, int *status_out)
{
    int hn = 0;
    if (headers && headers[0]) {
        for (int i = 0; headers[i] && hn < (int)sizeof(jsn_hdr) - 8; i++)
            jsn_hdr[hn++] = headers[i];
        if (hn >= 2 && !(jsn_hdr[hn - 2] == '\r' && jsn_hdr[hn - 1] == '\n')) {
            jsn_hdr[hn++] = '\r';
            jsn_hdr[hn++] = '\n';
        }
    }
    const char *cookie = js_cookie_header();
    if (cookie && cookie[0]) {
        const char *p = "Cookie: ";
        for (int i = 0; p[i] && hn < (int)sizeof(jsn_hdr) - 8; i++)
            jsn_hdr[hn++] = p[i];
        for (int i = 0; cookie[i] && hn < (int)sizeof(jsn_hdr) - 8; i++)
            jsn_hdr[hn++] = cookie[i];
        jsn_hdr[hn++] = '\r';
        jsn_hdr[hn++] = '\n';
    }
    jsn_hdr[hn] = 0;

    HttpRequest req;
    req.method = method ? method : "GET";
    req.host = 0;
    req.path = 0;
    req.headers = hn ? jsn_hdr : 0;
    req.body = (const u8 *)body;
    req.body_len = body ? (u32)strlen(body) : 0;
    req.out = out;
    req.max = max;
    req.timeout_ms = 12000;

    char err[64];
    err[0] = 0;
    int status = 0;
    int rc = net_http_request_url(url, &req, &status, err, sizeof(err));
    if (status_out) *status_out = status;
    if (rc < 0) return 0;

    /* Persist a Set-Cookie header from the final response into the jar. */
    const char *sc = net_http_set_cookie();
    if (sc && sc[0]) js_set_cookie_from_header(sc);
    return 1;
}

/* Host harness for kernel/tls.c.
 *
 *   tools/hosttest/tls.sh [host] [port] [path]
 *
 * Runs the exact TLS client that ships in the kernel against a real server.
 * This is how the HTTPS path gets validated without booting ReverticalOS.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>

#include "tls.h"

static int fd;

static int dump_on;

static int tp_send(void *ctx, const void *data, u32 len)
{
    (void)ctx;
    const unsigned char *p = (const unsigned char *)data;
    if (dump_on) {
        for (u32 i = 0; i < len; i++) fprintf(stderr, "%02x", p[i]);
        fprintf(stderr, "\n");
    }
    u32 sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n <= 0)
            return -1;
        sent += (u32)n;
    }
    return 0;
}

static int tp_recv(void *ctx, void *buf, u32 max)
{
    (void)ctx;
    ssize_t n = recv(fd, buf, max, 0);
    if (n == 0)
        return -1;
    if (n < 0)
        return -1;
    return (int)n;
}

static u64 tp_now(void *ctx) { (void)ctx; return 0; }

int main(int argc, char **argv)
{
    const char *host = argc > 1 ? argv[1] : "api.groq.com";
    const char *port = argc > 2 ? argv[2] : "443";
    const char *path = argc > 3 ? argv[3] : "/openai/v1/models";

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        printf("resolve failed for %s\n", host);
        return 2;
    }

    fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) { perror("socket"); return 2; }

    struct timeval tv = { 15, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        perror("connect");
        return 2;
    }
    freeaddrinfo(res);

    dump_on = getenv("TLS_DUMP") != NULL;

    static TlsConn conn;
    TlsTransport tr;
    tr.send = tp_send;
    tr.recv = tp_recv;
    tr.now_ms = tp_now;
    tr.ctx = NULL;

    int r = tls_connect(&conn, &tr, host);
    if (r != 0) {
        printf("FAIL handshake: %s (%d) alert=%u\n", tls_error_text(r), r,
               conn.alert);
        return 1;
    }
    printf("ok   handshake: %s\n", host);

    const char *body = argc > 4 ? argv[4] : NULL;
    char req[512];
    int rn;
    if (body)
        rn = snprintf(req, sizeof(req),
                      "POST %s HTTP/1.1\r\nHost: %s\r\n"
                      "User-Agent: ReverticalOS/1.1\r\n"
                      "Content-Type: application/json\r\n"
                      "Content-Length: %d\r\n"
                      "Connection: close\r\n\r\n%s",
                      path, host, (int)strlen(body), body);
    else
        rn = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.1\r\nHost: %s\r\n"
                      "User-Agent: ReverticalOS/1.1\r\nAccept: */*\r\n"
                      "Connection: close\r\n\r\n", path, host);
    if (tls_write(&conn, req, (u32)rn) < 0) {
        printf("FAIL write\n");
        return 1;
    }

    static char resp[65536];
    int got = 0;
    for (;;) {
        if (got >= (int)sizeof(resp) - 1)
            break;
        int n = tls_read(&conn, resp + got, (u32)(sizeof(resp) - 1 - got));
        if (n <= 0)
            break;
        got += n;
    }
    resp[got] = 0;
    tls_close(&conn);

    if (got <= 0) {
        printf("FAIL no response\n");
        return 1;
    }

    for (int i = 0; i < got; i++)
        if (resp[i] == '\r' || resp[i] == '\n') { resp[i] = 0; break; }
    printf("ok   %s\n", resp);
    printf("     %d bytes of response\n", got);
    return 0;
}

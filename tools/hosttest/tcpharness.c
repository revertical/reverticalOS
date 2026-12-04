/* Host harness: run the kernel's real TCP/HTTP client against a frame pipe.
 *
 * Frames arrive on stdin as one hex line each and leave on stdout the same
 * way, so tools/hosttest/tcpwire.py can act as the wire: it answers ARP,
 * completes the handshake, sends a response and closes.  This exercises
 * tcp_send/tcp_input/tcp_connect/tcp_read/tcp_retransmit for real, which the
 * socket-based harnesses never did.
 *
 *   cc -O1 -Ikernel -o tcpharness tools/hosttest/tcpharness.c \
 *      kernel/net.c kernel/tls.c kernel/aes.c kernel/x25519.c kernel/sha256.c
 *
 * See tools/hosttest/tcp.sh.
 */
#include "net.h"
#include "e1000.h"
#include "wifi.h"
#include "serial.h"
#include "timer.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>

int e1000_init(void) { return -1; }
int e1000_present(void) { return 0; }

void wifi_init(void) {}
void wifi_poll(void) {}

void serial_write(const char *s) { fputs(s, stderr); }

u64 timer_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u64)ts.tv_sec * 1000u + (u64)(ts.tv_nsec / 1000000);
}

static NetIf g_if;
static int g_in = 0;
static char g_line[5000];
static int g_linelen;

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void feed_line(const char *s)
{
    u8 frame[2048];
    int n = 0;
    while (s[0] && s[1] && s[0] != '\n') {
        int hi = hexval((unsigned char)s[0]);
        int lo = hexval((unsigned char)s[1]);
        if (hi < 0 || lo < 0) break;
        if (n < (int)sizeof(frame)) frame[n++] = (u8)((hi << 4) | lo);
        s += 2;
    }
    if (n > 0)
        netif_input(&g_if, frame, (u32)n);
}

/* Pull whatever the driver has written, one complete line at a time. */
void e1000_poll(void)
{
    char buf[4096];
    for (;;) {
        ssize_t r = read(g_in, buf, sizeof(buf));
        if (r <= 0) return;
        for (ssize_t i = 0; i < r; i++) {
            char c = buf[i];
            if (c == '\n') {
                g_line[g_linelen] = 0;
                if (g_linelen > 0) feed_line(g_line);
                g_linelen = 0;
            } else if (g_linelen < (int)sizeof(g_line) - 1) {
                g_line[g_linelen++] = c;
            }
        }
    }
}

static int fake_send(NetIf *ifp, const void *frame, u32 len)
{
    (void)ifp;
    const u8 *p = (const u8 *)frame;
    char out[4096];
    static const char hex[] = "0123456789abcdef";
    int k = 0;
    for (u32 i = 0; i < len && k < (int)sizeof(out) - 2; i++) {
        out[k++] = hex[p[i] >> 4];
        out[k++] = hex[p[i] & 15];
    }
    out[k++] = '\n';
    if (write(1, out, (size_t)k) < 0) return -1;
    return 0;
}

static u32 parse_ip(const char *s)
{
    u32 parts[4] = { 0, 0, 0, 0 };
    int n = 0;
    while (*s && n < 4) {
        if (*s >= '0' && *s <= '9') {
            parts[n] = parts[n] * 10u + (u32)(*s - '0');
            if (parts[n] > 255) return 0;
        } else if (*s == '.') n++;
        else return 0;
        s++;
    }
    if (n != 3) return 0;
    return (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
}

/* Resolve a list of names through the real resolver and print what came
   back.  tcpwire.py's "dns" mode answers the queries; two names are enough
   to catch a resolver that returns the previous answer for the next name. */
static int run_dns(int argc, char **argv)
{
    if (argc < 8) {
        fprintf(stderr, "usage: %s dns <ip> <mask> <gw> <mac> <name>...\n",
                argv[0]);
        return 2;
    }

    memset(&g_if, 0, sizeof(g_if));
    memcpy(g_if.name, "eth0", 5);
    g_if.up = 1;
    g_if.link = 1;
    g_if.dhcp_done = 1;
    g_if.send = fake_send;
    sscanf(argv[5], "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
           &g_if.mac[0], &g_if.mac[1], &g_if.mac[2],
           &g_if.mac[3], &g_if.mac[4], &g_if.mac[5]);
    net_init();
    net_register(&g_if);

    g_if.ip = parse_ip(argv[2]);
    g_if.mask = parse_ip(argv[3]);
    g_if.gw = parse_ip(argv[4]);
    g_if.dns = g_if.gw;

    int fl = fcntl(g_in, F_GETFL, 0);
    fcntl(g_in, F_SETFL, fl | O_NONBLOCK);

    for (int i = 6; i < argc; i++) {
        u32 ip = net_resolve(&g_if, argv[i], 4000);
        fprintf(stderr, "dns %s %s\n", argv[i], net_ip_text(ip));
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "dns") == 0)
        return run_dns(argc, argv);

    if (argc < 7) {
        fprintf(stderr,
                "usage: %s <ip> <mask> <gw> <mac> <dst-ip> <port> [path]\n",
                argv[0]);
        return 2;
    }
    const char *path = argc > 7 ? argv[7] : "/";

    memset(&g_if, 0, sizeof(g_if));
    memcpy(g_if.name, "eth0", 5);
    g_if.up = 1;
    g_if.link = 1;
    g_if.dhcp_done = 1;
    g_if.send = fake_send;
    sscanf(argv[4], "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
           &g_if.mac[0], &g_if.mac[1], &g_if.mac[2],
           &g_if.mac[3], &g_if.mac[4], &g_if.mac[5]);
    net_init();
    net_register(&g_if);

    g_if.ip = parse_ip(argv[1]);
    g_if.mask = parse_ip(argv[2]);
    g_if.gw = parse_ip(argv[3]);
    g_if.dns = g_if.gw;

    int fl = fcntl(g_in, F_GETFL, 0);
    fcntl(g_in, F_SETFL, fl | O_NONBLOCK);

    u32 dst = parse_ip(argv[5]);
    int port = atoi(argv[6]);

    HttpRequest req;
    memset(&req, 0, sizeof(req));
    req.method = "GET";
    req.host = "test.local";
    req.path = path;
    req.timeout_ms = 12000;

    static char out[70000];
    req.out = out;
    req.max = (int)sizeof(out);

    int status = 0;
    int r = net_http_request(&g_if, dst, (u16)port, &req, &status);
    fprintf(stderr, "harness: r=%d status=%d trace=%s\n", r, status,
            net_http_trace());
    if (r > 0)
        fwrite(out, 1, (size_t)r, stderr);
    return 0;
}

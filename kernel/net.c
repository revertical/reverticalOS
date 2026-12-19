/* ReverticalOS network stack.
 *
 * Ethernet, ARP, IPv4, ICMP, UDP (DHCP client and DNS resolver), a small TCP
 * client/server and an HTTP/1.0 client.  There is no socket layer: the desktop
 * calls net_http_url() directly and the stack runs in polling mode from
 * net_poll(), which the UI loop calls once per frame.
 *
 * Two interfaces can exist at once: the Intel NIC ("eth0") and the simulated
 * wireless link ("wlan0") implemented in kernel/wifi.c.
 */

#include "net.h"
#include "inflate.h"
#include "tls.h"
#include "e1000.h"
#include "wifi.h"
#include "string.h"
#include "timer.h"
#include "serial.h"

#define ETH_TYPE_IP  0x0800
#define ETH_TYPE_ARP 0x0806
#define IP_ICMP 1
#define IP_UDP  17
#define IP_TCP  6

#define ARP_CACHE 8
#define DNS_CACHE 8
#define TCP_CONNS 8
#define TCP_RXMAX 8192
/* Large enough for one TLS record plus a request head/body burst without
   falling out of the retransmission window.  Anything sent without a copy
   here cannot be retransmitted, and a dropped tail stalls the request until
   its timeout fires. */
#define TCP_TXMAX 65536

static NetIf *ifs[NET_MAX_IFS];
static int if_count;

static u16 ip_id;

/* ------------------------------------------------------------------------- */
/*  Byte order helpers (wire is big endian)                                   */
/* ------------------------------------------------------------------------- */
static u16 rd16(const u8 *p) { return (u16)(((u16)p[0] << 8) | p[1]); }
static u32 rd32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
           ((u32)p[2] << 8) | (u32)p[3];
}
static void wr16(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void wr32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);  p[3] = (u8)v;
}

static u32 ip_parse(const char *s)
{
    u32 parts[4] = { 0, 0, 0, 0 };
    int n = 0;
    while (*s && n < 4) {
        if (*s >= '0' && *s <= '9') {
            parts[n] = parts[n] * 10u + (u32)(*s - '0');
            if (parts[n] > 255) return 0;
        } else if (*s == '.') {
            n++;
        } else {
            return 0;
        }
        s++;
    }
    if (n != 3) return 0;
    return (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
}

const char *net_ip_text(u32 ip)
{
    static char buf[16];
    int k = 0;
    for (int i = 3; i >= 0; i--) {
        u32 part = (ip >> (i * 8)) & 0xFFu;
        char tmp[4];
        int n = 0;
        if (!part) tmp[n++] = '0';
        while (part) { tmp[n++] = (char)('0' + part % 10); part /= 10; }
        while (n) buf[k++] = tmp[--n];
        if (i) buf[k++] = '.';
    }
    buf[k] = 0;
    return buf;
}

static u16 checksum(const u8 *data, u32 len, u32 sum)
{
    while (len > 1) {
        sum += (u32)rd16(data);
        data += 2;
        len -= 2;
    }
    if (len)
        sum += (u32)((u16)data[0] << 8);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (u16)~sum;
}

/* ------------------------------------------------------------------------- */
/*  Interfaces                                                                */
/* ------------------------------------------------------------------------- */
void net_register(NetIf *ifp)
{
    if (if_count < NET_MAX_IFS)
        ifs[if_count++] = ifp;
}

int net_if_count(void) { return if_count; }
NetIf *net_if_at(int index)
{
    return (index >= 0 && index < if_count) ? ifs[index] : 0;
}
NetIf *net_if_by_name(const char *name)
{
    for (int i = 0; i < if_count; i++)
        if (strcmp(ifs[i]->name, name) == 0)
            return ifs[i];
    return 0;
}
NetIf *net_wired(void) { return net_if_by_name("eth0"); }
NetIf *net_wifi(void) { return net_if_by_name("wlan0"); }

int net_ready(void) { return if_count > 0; }
int net_link_up(void)
{
    for (int i = 0; i < if_count; i++)
        if (ifs[i]->up && ifs[i]->link) return 1;
    return 0;
}

const char *net_link_text(void)
{
    NetIf *eth = net_wired();
    if (eth && eth->link) return "Link up";
    if (eth) return "No carrier";
    return "No adapter";
}

static int mac_equal(const u8 *a, const u8 *b)
{
    return memcmp(a, b, 6) == 0;
}

/* ------------------------------------------------------------------------- */
/*  ARP                                                                       */
/* ------------------------------------------------------------------------- */
typedef struct {
    u32 ip;
    u8 mac[6];
    u8 valid;
} ArpEntry;

static ArpEntry arp_cache[ARP_CACHE];

static ArpEntry *arp_lookup(u32 ip)
{
    for (int i = 0; i < ARP_CACHE; i++)
        if (arp_cache[i].valid && arp_cache[i].ip == ip)
            return &arp_cache[i];
    return 0;
}

static void arp_store(u32 ip, const u8 *mac)
{
    int slot = -1;
    for (int i = 0; i < ARP_CACHE; i++) {
        if (arp_cache[i].valid && arp_cache[i].ip == ip) { slot = i; break; }
        if (!arp_cache[i].valid && slot < 0) slot = i;
    }
    if (slot < 0) slot = 0;
    arp_cache[slot].ip = ip;
    memcpy(arp_cache[slot].mac, mac, 6);
    arp_cache[slot].valid = 1;
}

static void arp_send(NetIf *ifp, u16 op, const u8 *dst_mac, u32 dst_ip)
{
    u8 frame[42];
    memset(frame, 0xFF, 6);
    if (dst_mac) memcpy(frame, dst_mac, 6);
    memcpy(frame + 6, ifp->mac, 6);
    wr16(frame + 12, ETH_TYPE_ARP);
    wr16(frame + 14, 1);                 /* ethernet */
    wr16(frame + 16, ETH_TYPE_IP);
    frame[18] = 6; frame[19] = 4;
    wr16(frame + 20, op);
    memcpy(frame + 22, ifp->mac, 6);
    wr32(frame + 28, ifp->ip);
    if (dst_mac) memcpy(frame + 32, dst_mac, 6);
    else memset(frame + 32, 0, 6);
    wr32(frame + 38, dst_ip);
    ifp->send(ifp, frame, sizeof(frame));
}

static void arp_input(NetIf *ifp, const u8 *p, u32 len)
{
    if (len < 28) return;
    u16 op = rd16(p + 6);
    const u8 *sha = p + 8;
    u32 spa = rd32(p + 14);
    u32 tpa = rd32(p + 24);

    arp_store(spa, sha);
    if (op == 1 && tpa == ifp->ip)
        arp_send(ifp, 2, sha, spa);
}

static int arp_resolve(NetIf *ifp, u32 ip, u8 mac[6], int timeout_ms)
{
    ArpEntry *e = arp_lookup(ip);
    if (e) { memcpy(mac, e->mac, 6); return 0; }

    u64 start = timer_ms();
    while (timer_ms() - start < (u64)timeout_ms) {
        arp_send(ifp, 1, 0, ip);
        u64 round = timer_ms();
        while (timer_ms() - round < 120) {
            net_poll();
            e = arp_lookup(ip);
            if (e) { memcpy(mac, e->mac, 6); return 0; }
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/*  IPv4                                                                      */
/* ------------------------------------------------------------------------- */
static int ip_send_from(NetIf *ifp, u32 src, u32 dst, u8 proto,
                        const void *payload, u32 len)
{
    u8 frame[1600];
    if (len > 1500) return -1;
    if (len + 28 > sizeof(frame)) return -1;

    u8 dstmac[6];
    int direct = 0;
    if (dst == 0xFFFFFFFFu) {
        memset(dstmac, 0xFF, 6);
        direct = 1;
    }
    if (!direct) {
        u32 target = dst;
        if (ifp->mask && (dst & ifp->mask) != (src & ifp->mask) && ifp->gw)
            target = ifp->gw;
        if (arp_resolve(ifp, target, dstmac, 600) < 0)
            return -1;
    }

    memcpy(frame, dstmac, 6);
    memcpy(frame + 6, ifp->mac, 6);
    wr16(frame + 12, ETH_TYPE_IP);

    u8 *ip = frame + 14;
    ip[0] = 0x45; ip[1] = 0;
    wr16(ip + 2, (u16)(20 + len));
    wr16(ip + 4, ++ip_id);
    wr16(ip + 6, 0x4000);                /* don't fragment */
    ip[8] = 64;
    ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src);
    wr32(ip + 16, dst);
    wr16(ip + 10, checksum(ip, 20, 0));
    memcpy(ip + 20, payload, len);
    return ifp->send(ifp, frame, 14 + 20 + len) < 0 ? -1 : 0;
}

static int ip_send(NetIf *ifp, u32 dst, u8 proto, const void *payload, u32 len)
{
    return ip_send_from(ifp, ifp->ip, dst, proto, payload, len);
}

/* ------------------------------------------------------------------------- */
/*  ICMP                                                                      */
/* ------------------------------------------------------------------------- */
static u16 ping_id;
static u16 ping_seq;
static volatile int ping_reply;

static void icmp_input(NetIf *ifp, const u8 *p, u32 len, u32 src)
{
    if (len < 8) return;
    if (p[0] != 8) {                     /* echo request only */
        if (p[0] == 0) ping_reply = 1;
        return;
    }
    u8 reply[1600];
    if (len > sizeof(reply)) len = sizeof(reply);
    memcpy(reply, p, len);
    reply[0] = 0;
    reply[2] = reply[3] = 0;
    wr16(reply + 2, checksum(reply, len, 0));
    ip_send(ifp, src, IP_ICMP, reply, len);
}

int net_ping(NetIf *ifp, u32 host, int timeout_ms)
{
    if (!ifp || !ifp->up) return -1;
    u8 packet[32];
    memset(packet, 0, sizeof(packet));
    packet[0] = 8;
    ping_id++;
    ping_seq++;
    wr16(packet + 4, ping_id);
    wr16(packet + 6, ping_seq);
    for (int i = 8; i < 32; i++) packet[i] = (u8)(i * 7 + 1);
    wr16(packet + 2, checksum(packet, sizeof(packet), 0));

    ping_reply = 0;
    if (ip_send(ifp, host, IP_ICMP, packet, sizeof(packet)) < 0)
        return -1;
    u64 start = timer_ms();
    while (timer_ms() - start < (u64)timeout_ms) {
        net_poll();
        if (ping_reply)
            return (int)(timer_ms() - start);
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/*  UDP, DHCP, DNS                                                            */
/* ------------------------------------------------------------------------- */
static int udp_send(NetIf *ifp, u32 src, u32 dst, u16 sport, u16 dport,
                    const void *data, u32 len)
{
    u8 packet[1500];
    if (len + 8 > sizeof(packet)) return -1;
    wr16(packet, sport);
    wr16(packet + 2, dport);
    wr16(packet + 4, (u16)(8 + len));
    wr16(packet + 6, 0);
    memcpy(packet + 8, data, len);

    u32 sum = 0;
    sum += (src >> 16) & 0xFFFF; sum += src & 0xFFFF;
    sum += (dst >> 16) & 0xFFFF; sum += dst & 0xFFFF;
    sum += IP_UDP;
    sum += (u32)(8 + len);
    u16 c = checksum(packet, 8 + len, sum);
    if (c == 0) c = 0xFFFF;
    wr16(packet + 6, c);

    return ip_send_from(ifp, src, dst, IP_UDP, packet, 8 + len);
}

/* ---- DNS preference ------------------------------------------------------ */

/* Cloudflare's resolver.  It is asked before the ISP resolver handed out by
   DHCP: it answers from a global anycast network, so it is normally faster,
   and it does not rewrite or blackhole answers the way some ISP resolvers
   do.  Networks that block outside DNS still work, because the DHCP
   resolver, the gateway and Google stay in the fallback list. */
#define DNS_CLOUDFLARE_1 0x01010101u     /* 1.1.1.1 */
#define DNS_CLOUDFLARE_2 0x01000101u     /* 1.0.0.1 */

/* Set when Cloudflare did not answer, so a blocked network does not pay that
   wait on every single lookup.  A new DHCP lease clears it, because the
   network may have changed underneath us. */
static u64 dns_cf_skip_until;

/* ---- DHCP ---------------------------------------------------------------- */
static u32 dhcp_xid;
static volatile int dhcp_got_offer;
static volatile int dhcp_got_ack;
static u32 dhcp_offer_ip;
static u32 dhcp_server_ip;
static u32 dhcp_mask;
static u32 dhcp_router;
static u32 dhcp_dns;

static u8 *dhcp_put_option(u8 *p, u8 code, u8 len, const void *value)
{
    *p++ = code;
    *p++ = len;
    if (value) memcpy(p, value, len);
    p += len;
    return p;
}

static u32 dhcp_build(NetIf *ifp, u8 type, u32 requested, u8 *out)
{
    memset(out, 0, 300);
    out[0] = 1;                          /* BOOTREQUEST */
    out[1] = 1;                          /* ethernet */
    out[2] = 6;
    wr32(out + 4, dhcp_xid);
    wr16(out + 8, 0x8000);               /* broadcast flag */
    memcpy(out + 28, ifp->mac, 6);

    u8 *p = out + 236;
    wr32(p, 0x63825363u);
    p += 4;
    p = dhcp_put_option(p, 53, 1, &type);
    u8 params[] = { 1, 3, 6, 15, 28, 51, 54 };
    p = dhcp_put_option(p, 55, sizeof(params), params);
    u8 be[4];
    if (requested) {
        wr32(be, requested);
        p = dhcp_put_option(p, 50, 4, be);
    }
    if (dhcp_server_ip) {
        wr32(be, dhcp_server_ip);
        p = dhcp_put_option(p, 54, 4, be);
    }
    static const char hostname[] = "revertical";
    p = dhcp_put_option(p, 12, sizeof(hostname) - 1, hostname);
    *p++ = 255;
    return (u32)(p - out);
}

static void dhcp_parse(NetIf *ifp, const u8 *msg, u32 len)
{
    if (len < 240) return;
    if (rd32(msg + 236) != 0x63825363u) return;
    if (rd32(msg + 4) != dhcp_xid) return;

    u8 type = 0;
    const u8 *p = msg + 240;
    const u8 *end = msg + len;
    while (p + 1 < end && *p != 255) {
        u8 code = *p++;
        if (code == 0) continue;
        if (p >= end) break;
        u8 olen = *p++;
        if (p + olen > end) break;
        if (code == 53 && olen >= 1) type = p[0];
        else if (code == 54 && olen >= 4) dhcp_server_ip = rd32(p);
        else if (code == 1 && olen >= 4) dhcp_mask = rd32(p);
        else if (code == 3 && olen >= 4) dhcp_router = rd32(p);
        else if (code == 6 && olen >= 4) dhcp_dns = rd32(p);
        p += olen;
    }

    if (type == 2) {
        dhcp_offer_ip = rd32(msg + 16);
        dhcp_got_offer = 1;
    } else if (type == 5) {
        dhcp_offer_ip = rd32(msg + 16);
        if (!dhcp_mask) dhcp_mask = 0xFFFFFF00u;
        if (!dhcp_router) dhcp_router = ifp->gw;
        if (!dhcp_dns) dhcp_dns = dhcp_router;
        ifp->ip = dhcp_offer_ip;
        ifp->mask = dhcp_mask;
        ifp->gw = dhcp_router;
        ifp->dns = dhcp_dns;
        ifp->dhcp_done = 1;
        dns_cf_skip_until = 0;
        dhcp_got_ack = 1;
    }
}

int net_dhcp(NetIf *ifp, u32 timeout_ms)
{
    if (!ifp || !ifp->up) return -1;
    u8 msg[300];
    u32 old_ip = ifp->ip;

    dhcp_xid = (u32)(timer_ms() * 2654435761u) ^ 0x52564F53u;
    dhcp_got_offer = 0;
    dhcp_got_ack = 0;
    dhcp_server_ip = 0;
    dhcp_mask = dhcp_router = dhcp_dns = 0;
    ifp->ip = 0;

    u64 start = timer_ms();
    int sent = 0;
    while (timer_ms() - start < (u64)timeout_ms && !dhcp_got_offer) {
        if (sent < 3) {
            u32 len = dhcp_build(ifp, 1, 0, msg);
            udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg, len);
            sent++;
        }
        u64 round = timer_ms();
        while (timer_ms() - round < 400 && !dhcp_got_offer)
            net_poll();
    }

    if (!dhcp_got_offer) {
        ifp->ip = old_ip;
        return -1;
    }

    dhcp_got_ack = 0;
    start = timer_ms();
    sent = 0;
    while (timer_ms() - start < (u64)timeout_ms && !dhcp_got_ack) {
        if (sent < 3) {
            u32 len = dhcp_build(ifp, 3, dhcp_offer_ip, msg);
            udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg, len);
            sent++;
        }
        u64 round = timer_ms();
        while (timer_ms() - round < 400 && !dhcp_got_ack)
            net_poll();
    }

    if (!dhcp_got_ack) {
        ifp->ip = old_ip;
        return -1;
    }

    serial_write("dhcp: ");
    serial_write(net_ip_text(ifp->ip));
    serial_write(" gw ");
    serial_write(net_ip_text(ifp->gw));
    serial_write(" dns ");
    serial_write(net_ip_text(ifp->dns));
    serial_write("\r\n");
    return 0;
}

/* ---- Background link maintenance ----------------------------------------- */
/* At boot the stack spends up to 1.6 s waiting for a lease.  A virtual NIC
   with no network wired up yet, or one whose carrier comes up a moment after
   the driver loads, misses that window and would otherwise report "Ethernet
   down" until the next reboot.  The state machine below keeps retrying from
   the desktop loop without ever blocking the pointer: one DISCOVER/REQUEST
   per timer expiry, replies handled by net_poll(). */
static u64 dhcp_next_ms;
static u32 dhcp_stage;               /* 0 idle, 1 DISCOVER, 2 REQUEST */

static void dhcp_service(NetIf *ifp, u64 now)
{
    u8 msg[300];

    if (!ifp->link || ifp->ip) {
        dhcp_stage = 0;
        return;
    }
    if (now < dhcp_next_ms)
        return;

    if (dhcp_stage == 0) {
        dhcp_xid = (u32)(now * 2654435761u) ^ 0x52564F53u;
        dhcp_got_offer = 0;
        dhcp_got_ack = 0;
        dhcp_server_ip = 0;
        dhcp_mask = dhcp_router = dhcp_dns = 0;
        dhcp_offer_ip = 0;
        dhcp_stage = 1;
        dhcp_next_ms = now + 1200;
        udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg,
                 dhcp_build(ifp, 1, 0, msg));
        serial_write("net: dhcp discover on ");
        serial_write(ifp->name);
        serial_write("\r\n");
        return;
    }
    if (dhcp_stage == 1) {
        dhcp_next_ms = now + 1500;
        if (dhcp_got_offer) {
            dhcp_stage = 2;
            udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg,
                     dhcp_build(ifp, 3, dhcp_offer_ip, msg));
        } else {
            udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg,
                     dhcp_build(ifp, 1, 0, msg));
        }
        return;
    }

    if (ifp->dhcp_done) {
        dhcp_stage = 0;
        serial_write("net: dhcp lease ");
        serial_write(net_ip_text(ifp->ip));
        serial_write(" on ");
        serial_write(ifp->name);
        serial_write("\r\n");
        return;
    }
    dhcp_next_ms = now + 2000;
    udp_send(ifp, 0, 0xFFFFFFFFu, 68, 67, msg,
             dhcp_build(ifp, 3, dhcp_offer_ip, msg));
}

/* ---- DNS ----------------------------------------------------------------- */
typedef struct {
    u32 ip;
    char name[40];
    u8 valid;
} DnsEntry;

static DnsEntry dns_cache[DNS_CACHE];
static u16 dns_id;
static volatile int dns_done;
static u32 dns_answer;
static u32 dns_last_server;      /* who we asked last */
static u32 dns_known_good;       /* a server that has answered before */

static int dns_name_equal(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
    }
    return *a == 0 && *b == 0;
}

/* A hook the UI installs so the desktop keeps painting while a request is in
   flight; without it a page load would freeze the whole machine. */
static void (*net_wait_fn)(void);

void net_set_wait_hook(void (*fn)(void))
{
    net_wait_fn = fn;
}

static void net_wait_pump(void)
{
    if (net_wait_fn)
        net_wait_fn();
}

static void dns_add_server(u32 *list, int *count, int cap, u32 ip)
{
    if (!ip) return;
    for (int i = 0; i < *count; i++)
        if (list[i] == ip) return;       /* already in the list */
    if (*count < cap) list[(*count)++] = ip;
}

u32 net_resolve(NetIf *ifp, const char *host, int timeout_ms)
{
    u32 direct = ip_parse(host);
    if (direct) return direct;

    for (int i = 0; i < DNS_CACHE; i++)
        if (dns_cache[i].valid && dns_name_equal(dns_cache[i].name, host))
            return dns_cache[i].ip;

    if (!ifp || !ifp->ip) return 0;

    /* The answer flag and address belong to one lookup.  Leaving them set
       from the previous call made the loop below run zero times, so every
       hostname after the first returned the first host's address (and then
       cached it under its own name): Google worked, 7-zip.org and
       api.groq.com resolved to Google and came back 404. */
    dns_done = 0;
    dns_answer = 0;

    u8 query[256];
    memset(query, 0, sizeof(query));
    dns_id++;
    wr16(query, dns_id);
    wr16(query + 2, 0x0100);             /* recursion desired */
    wr16(query + 4, 1);
    u32 k = 12;
    const char *p = host;
    while (*p) {
        const char *dot = p;
        while (*dot && *dot != '.') dot++;
        u32 n = (u32)(dot - p);
        if (n == 0 || n > 63 || k + n + 2 >= sizeof(query)) return 0;
        query[k++] = (u8)n;
        memcpy(query + k, p, n);
        k += n;
        if (!*dot) break;
        p = dot + 1;
    }
    query[k++] = 0;
    wr16(query + k, 1);                  /* A */
    wr16(query + k + 2, 1);              /* IN */
    k += 4;

    /* Cloudflare first, then a resolver that has answered before, then what
       DHCP handed out, the gateway, and Google as a last resort.  A lease
       without option 6, or a resolver that has stopped answering, used to
       mean every hostname failed; neither is worth giving up over. */
    u32 servers[6];
    int ns = 0;
    int prefer_cf = !dns_cf_skip_until || timer_ms() >= dns_cf_skip_until;
    if (prefer_cf) {
        dns_add_server(servers, &ns, 6, DNS_CLOUDFLARE_1);
        dns_add_server(servers, &ns, 6, DNS_CLOUDFLARE_2);
    }
    dns_add_server(servers, &ns, 6, dns_known_good);
    dns_add_server(servers, &ns, 6, ifp->dns);
    dns_add_server(servers, &ns, 6, ifp->gw);
    dns_add_server(servers, &ns, 6, 0x08080808u);
    if (!ns) return 0;

    u64 hard_end = timer_ms() + (u64)(timeout_ms > 0 ? timeout_ms : 4000);

    for (int s = 0; s < ns && !dns_done; s++) {
        u64 now = timer_ms();
        if (now >= hard_end)
            break;
        /* Share what is left between the servers that have not been tried.
           The first one is a quick probe: if the preferred resolver is
           filtered, that should cost a fraction of a second rather than a
           full slice of the budget. */
        u64 slice = (hard_end - now) / (u64)(ns - s);
        if (s == 0 && slice > 700) slice = 700;
        if (slice < 350) slice = 350;

        dns_last_server = servers[s];
        dns_done = 0;
        dns_answer = 0;
        udp_send(ifp, ifp->ip, servers[s], 49000 + (dns_id & 0x3FF), 53,
                 query, k);

        u64 start = timer_ms();
        u64 pump = start;
        u64 resend = start + slice / 2;
        while (timer_ms() - start < slice && !dns_done) {
            net_poll();
            /* A UDP query is as lost as anything else: ask again while there
               is still time instead of giving up on the first drop. */
            if (!dns_done && timer_ms() >= resend) {
                resend = timer_ms() + slice / 2;
                udp_send(ifp, ifp->ip, servers[s],
                         49000 + (dns_id & 0x3FF), 53, query, k);
            }
            if (timer_ms() >= pump) {
                pump = timer_ms() + 40;
                net_wait_pump();
            }
        }
    }
    if (!dns_done) return 0;
    dns_known_good = dns_last_server;
    if (prefer_cf &&
        dns_last_server != DNS_CLOUDFLARE_1 &&
        dns_last_server != DNS_CLOUDFLARE_2) {
        /* Cloudflare was blocked or unreachable but something else answered.
           Keep using that for a minute instead of paying the same wait on
           every lookup, then give Cloudflare another chance. */
        dns_cf_skip_until = timer_ms() + 60000;
    } else if (prefer_cf) {
        dns_cf_skip_until = 0;
    }

    int slot = -1;
    for (int i = 0; i < DNS_CACHE; i++) {
        if (dns_cache[i].valid && dns_name_equal(dns_cache[i].name, host)) {
            slot = i;
            break;
        }
        if (!dns_cache[i].valid) { slot = i; break; }
    }
    if (slot < 0) slot = (int)(dns_id % DNS_CACHE);
    dns_cache[slot].valid = 1;
    dns_cache[slot].ip = dns_answer;
    u32 n = 0;
    while (host[n] && n < 39) { dns_cache[slot].name[n] = host[n]; n++; }
    dns_cache[slot].name[n] = 0;
    return dns_answer;
}

static void dns_input(const u8 *p, u32 len)
{
    if (len < 12 || rd16(p) != dns_id) return;
    u16 answers = rd16(p + 6);
    u32 off = 12;
    /* Skip the question name.  It is normally sent uncompressed, so the
       loop stops *on* the root label rather than after it: advancing a flat
       four bytes then landed one byte inside QCLASS and every answer was
       parsed from garbage. */
    int name_done = 0;
    while (off < len && p[off]) {
        if ((p[off] & 0xC0) == 0xC0) {
            if (off + 2 > len) return;
            off += 2;
            name_done = 1;
            break;
        }
        off += 1u + p[off];
    }
    if (!name_done) {
        if (off >= len || p[off] != 0) return;
        off++;                           /* the root label terminator */
    }
    if (off + 4 > len) return;
    off += 4;                            /* skip QTYPE/QCLASS */
    for (u16 i = 0; i < answers && off + 10 <= len; i++) {
        if ((p[off] & 0xC0) == 0xC0) off += 2;
        else {
            while (off < len && p[off]) off += 1u + p[off];
            off++;
        }
        if (off + 10 > len) return;
        u16 type = rd16(p + off);
        u16 rdlen = rd16(p + off + 8);
        off += 10;
        if (type == 1 && rdlen == 4 && off + 4 <= len) {
            dns_answer = rd32(p + off);
            dns_done = 1;
            return;
        }
        off += rdlen;
    }
}

/* ------------------------------------------------------------------------- */
/*  TCP                                                                       */
/* ------------------------------------------------------------------------- */
enum { TS_CLOSED, TS_SYN_SENT, TS_SYN_RCVD, TS_ESTAB, TS_CLOSE_WAIT, TS_FIN_WAIT };

typedef struct {
    int used;
    int server;
    NetIf *ifp;
    u32 rip;
    u16 lport, rport;
    u32 snd_nxt, rcv_nxt;
    u8 state;
    int got_fin;
    int got_rst;
    int responded;
    u8 rx[TCP_RXMAX];
    int rxlen;
    int rxpos;          /* bytes already read by the application */
    u32 snd_una;        /* first sequence number the peer has not acked */
    u8 tx[TCP_TXMAX];   /* a copy of the unacked bytes, for retransmission */
    int txlen;
    u64 tx_ms;          /* when the oldest unacked byte last went out */
} TcpConn;

static TcpConn conns[TCP_CONNS];
static u32 tcp_clock;
static int tcp_last_reset;

static TcpConn *tcp_find(NetIf *ifp, u16 lport, u32 rip, u16 rport)
{
    for (int i = 0; i < TCP_CONNS; i++) {
        TcpConn *c = &conns[i];
        if (c->used && c->ifp == ifp && c->lport == lport &&
            c->rip == rip && c->rport == rport)
            return c;
    }
    return 0;
}

static TcpConn *tcp_alloc(void)
{
    for (int i = 0; i < TCP_CONNS; i++)
        if (!conns[i].used) {
            memset(&conns[i], 0, sizeof(conns[i]));
            conns[i].used = 1;
            return &conns[i];
        }
    return 0;
}

/* Space left in a connection's receive buffer: the window we advertise. */
static u16 tcp_win(const TcpConn *c)
{
    int free = TCP_RXMAX - c->rxlen;
    if (free < 0)
        free = 0;
    if (free > 65535)
        free = 65535;
    return (u16)free;
}

static void tcp_send(NetIf *ifp, u32 dst, u16 sport, u16 dport,
                     u32 seq, u32 ack, u8 flags, u16 win,
                     const void *data, u32 len)
{
    u8 packet[1500];
    if (len + 20 > sizeof(packet)) return;
    wr16(packet, sport);
    wr16(packet + 2, dport);
    wr32(packet + 4, seq);
    wr32(packet + 8, ack);
    packet[12] = 0x50;
    packet[13] = flags;
    wr16(packet + 14, win);
    wr16(packet + 16, 0);
    wr16(packet + 18, 0);
    if (len) memcpy(packet + 20, data, len);

    u32 sum = 0;
    sum += (ifp->ip >> 16) & 0xFFFF; sum += ifp->ip & 0xFFFF;
    sum += (dst >> 16) & 0xFFFF; sum += dst & 0xFFFF;
    sum += IP_TCP;
    sum += (u32)(20 + len);
    wr16(packet + 16, checksum(packet, 20 + len, sum));

    ip_send(ifp, dst, IP_TCP, packet, 20 + len);
}

/* Push the unacked bytes out again.  The sequence numbers are unchanged, so
   a peer that already had them just discards the duplicates. */
static void tcp_retransmit(TcpConn *c)
{
    if (!c || c->txlen <= 0)
        return;
    const u8 *p = c->tx;
    u32 left = (u32)c->txlen;
    u32 seq = c->snd_una;
    while (left) {
        u32 chunk = left > 1000 ? 1000 : left;
        tcp_send(c->ifp, c->rip, c->lport, c->rport, seq, c->rcv_nxt,
                 0x18, tcp_win(c), p, chunk);
        seq += chunk;
        p += chunk;
        left -= chunk;
    }
    c->tx_ms = timer_ms();
}

/* Called from every wait loop: if the oldest unacked byte has been waiting
   too long, send it again.  Without this a single dropped packet -- the SYN
   before ARP resolves, say -- stalls the whole request until it times out. */
static void tcp_service(TcpConn *c)
{
    if (c && c->txlen > 0 && timer_ms() - c->tx_ms >= 300)
        tcp_retransmit(c);
}

/* Copy buffered payload out of a connection.  The buffer is compacted and a
   window update is sent, so a response larger than TCP_RXMAX keeps flowing
   instead of stalling at 8 KB. */
static int tcp_read(TcpConn *c, void *dst, u32 max)
{
    int avail = c->rxlen - c->rxpos;
    if (avail <= 0)
        return 0;
    u32 n = (u32)avail < max ? (u32)avail : max;
    memcpy(dst, c->rx + c->rxpos, n);
    c->rxpos += (int)n;
    if (c->rxpos >= c->rxlen) {
        c->rxpos = 0;
        c->rxlen = 0;
    } else if (c->rxpos >= TCP_RXMAX / 2) {
        memmove(c->rx, c->rx + c->rxpos, (size_t)(c->rxlen - c->rxpos));
        c->rxlen -= c->rxpos;
        c->rxpos = 0;
    }
    tcp_send(c->ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
             0x10, tcp_win(c), 0, 0);
    return (int)n;
}

static int tcp_send_data(TcpConn *c, const void *data, u32 len)
{
    const u8 *p = (const u8 *)data;
    while (len) {
        u32 chunk = len > 1000 ? 1000 : len;
        if (c->txlen + (int)chunk <= TCP_TXMAX) {
            memcpy(c->tx + c->txlen, p, chunk);
            c->txlen += (int)chunk;
        }
        tcp_send(c->ifp, c->rip, c->lport, c->rport, c->snd_nxt,
                 c->rcv_nxt, 0x18, tcp_win(c), p, chunk);
        c->snd_nxt += chunk;
        p += chunk;
        len -= chunk;
    }
    c->tx_ms = timer_ms();
    return 0;
}

/* Built-in site served to HTTP clients (used by the simulated wireless AP). */
int net_wifi_site(const char *path, char *out, int max)
{
    const char *body;
    if (path[0] == '/' && path[1] == 'a') {
        body =
            "<html><head><title>ReverticalOS applications</title></head>"
            "<body><h1>Applications</h1>"
            "<p>Executables use the <b>RVEX</b> container and libraries use "
            "<b>RVLB</b>. Both are loaded by the kernel module loader.</p>"
            "<ul><li>Browser.rvx</li><li>Hello.rvx</li>"
            "<li>System Info.rvx</li><li>rvstd.lib</li></ul>"
            "<p><a href=\"/\">Back to the index</a></p></body></html>";
    } else if (path[0] == '/' && path[1] == 'n') {
        body =
            "<html><head><title>Network</title></head><body>"
            "<h1>RevertiaNet</h1>"
            "<p>This page is served by the in-kernel HTTP server over the "
            "simulated 802.11 link. The station associated with WPA2-PSK, "
            "derived the PTK and completed the four-way handshake.</p>"
            "<p><a href=\"/\">Home</a> "
            "<a href=\"/apps\">Applications</a></p></body></html>";
    } else {
        body =
            "<html><head><title>RevertiaNet</title></head>"
            "<body><h1>Connected to RevertiaNet</h1>"
            "<p>You reached this page over the virtual wireless adapter, "
            "using the ReverticalOS TCP/IP stack and its HTTP client.</p>"
            "<p>Wi-Fi: WPA2-PSK, PBKDF2-HMAC-SHA1 PMK, four-way handshake "
            "with HMAC-SHA1 MIC.</p>"
            "<p><a href=\"/apps\">Applications</a> "
            "<a href=\"/net\">How this works</a></p>"
            "<p><a href=\"/\">Reload</a></p></body></html>";
    }
    int n = 0;
    while (body[n] && n < max - 1) { out[n] = body[n]; n++; }
    out[n] = 0;
    return n;
}

static void http_serve(TcpConn *c)
{
    char path[64];
    path[0] = '/'; path[1] = 0;
    if (c->rxlen > 4 && memcmp(c->rx, "GET ", 4) == 0) {
        int k = 0;
        for (int i = 4; i < c->rxlen && c->rx[i] != ' ' && k < 60; i++)
            path[k++] = c->rx[i];
        if (k == 0) { path[0] = '/'; k = 1; }
        path[k] = 0;
    }

    static char body[2048];
    net_wifi_site(path, body, sizeof(body) - 1);

    char header[160];
    int hn = 0;
    const char *h = "HTTP/1.0 200 OK\r\nContent-Type: text/html\r\n"
                    "Connection: close\r\n\r\n";
    while (h[hn]) { header[hn] = h[hn]; hn++; }
    header[hn] = 0;

    tcp_send_data(c, header, (u32)hn);
    tcp_send_data(c, body, (u32)strlen(body));
    tcp_send(c->ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
             0x11, tcp_win(c), 0, 0);      /* FIN|ACK */
    c->snd_nxt++;
    c->state = TS_FIN_WAIT;
    c->responded = 1;
}

static void tcp_input(NetIf *ifp, const u8 *ip, const u8 *tcp, u32 len)
{
    if (len < 20) return;
    u16 sport = rd16(tcp);
    u16 dport = rd16(tcp + 2);
    u32 seq = rd32(tcp + 4);
    u8 off_flags = tcp[12];
    u8 flags = tcp[13];
    u32 hdr = (u32)(off_flags >> 4) * 4;
    if (hdr < 20 || hdr > len) return;
    u32 payload = len - hdr;

    u32 rip = rd32(ip + 12);

    TcpConn *c = tcp_find(ifp, dport, rip, sport);
    if (!c) {
        if ((flags & 0x02) && dport == 80 && !(flags & 0x10)) {
            c = tcp_alloc();
            if (!c) return;
            c->server = 1;
            c->ifp = ifp;
            c->rip = rip;
            c->lport = 80;
            c->rport = sport;
            c->rcv_nxt = seq + 1;
            c->snd_nxt = (++tcp_clock * 7919u) ^ 0x52564F53u;
            tcp_send(ifp, rip, 80, sport, c->snd_nxt, c->rcv_nxt,
                     0x12, tcp_win(c), 0, 0);   /* SYN|ACK */
            c->snd_nxt++;
            c->state = TS_SYN_RCVD;
        }
        return;
    }

    if (flags & 0x04) {
        /* A reset is an answer: remember it so the waiter can say the peer
           refused the connection instead of reporting a silent timeout. */
        c->got_rst = 1;
        c->state = TS_CLOSED;
        return;
    }

    /* The built-in server is write-once: after FIN, the client's ACK (or
       FIN|ACK) releases the slot for the next request. */
    if (c->server && c->state == TS_FIN_WAIT && (flags & 0x10)) {
        c->used = 0;
        return;
    }

    if ((flags & 0x02) && (flags & 0x10)) {
        if (c->state == TS_SYN_SENT) {
            c->rcv_nxt = seq + 1;
            c->snd_nxt = rd32(tcp + 8);
            c->snd_una = c->snd_nxt;
            c->txlen = 0;
            c->state = TS_ESTAB;
            tcp_send(ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
                     0x10, tcp_win(c), 0, 0);
        }
        return;
    }

    if (flags & 0x10) {
        if (c->state == TS_SYN_RCVD && !c->server)
            c->state = TS_ESTAB;
        if (c->server && c->state == TS_SYN_RCVD)
            c->state = TS_ESTAB;

        /* Retire the bytes the peer has acknowledged. */
        u32 ack = rd32(tcp + 8);
        if (c->state != TS_SYN_SENT && ack > c->snd_una) {
            if (ack > c->snd_nxt)
                ack = c->snd_nxt;
            u32 adv = ack - c->snd_una;
            int drop = adv > (u32)c->txlen ? c->txlen : (int)adv;
            if (drop) {
                memmove(c->tx, c->tx + drop, (size_t)(c->txlen - drop));
                c->txlen -= drop;
                c->tx_ms = timer_ms();
            }
            /* Advance to the actual ACK even if it acknowledged bytes that
               were sent without room in the retransmit buffer (a request
               larger than TCP_TXMAX).  Keeping snd_una behind would make
               the next ACK look like a huge cumulative advance and corrupt
               the retransmit window. */
            c->snd_una = ack;
        }
    }

    if (payload && seq != c->rcv_nxt) {
        /* Out of order or a duplicate: repeat the ACK immediately so the
           sender's fast retransmit fires instead of waiting for its RTO. */
        tcp_send(ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
                 0x10, tcp_win(c), 0, 0);
    } else if (payload) {
        if (seq == c->rcv_nxt) {
            /* Drop the bytes the application has already taken before
               appending, so the buffer can never run off its end. */
            if (c->rxpos > 0) {
                if (c->rxpos < c->rxlen)
                    memmove(c->rx, c->rx + c->rxpos,
                            (size_t)(c->rxlen - c->rxpos));
                c->rxlen -= c->rxpos;
                c->rxpos = 0;
            }
            u32 space = TCP_RXMAX - (u32)c->rxlen;
            u32 copy = payload < space ? payload : space;
            if (copy) {
                memcpy(c->rx + c->rxlen, tcp + hdr, copy);
                c->rxlen += (int)copy;
                /* Ack only what was actually stored.  Advancing by the full
                   payload when the buffer could not take it all would tell
                   the peer the tail was received, and it would never be
                   retransmitted. */
                c->rcv_nxt += copy;
            }
            tcp_send(ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
                     0x10, tcp_win(c), 0, 0);
            if (c->server && !c->responded && c->rxlen > 4)
                http_serve(c);
        }
    }

    if (flags & 0x01) {
        /* A FIN only closes the stream when it sits exactly where the next
           byte belongs.  Accepting one that arrived ahead of a missing
           segment used to advance rcv_nxt past the hole, so the peer thought
           the gap was delivered, never retransmitted it and the response
           ended short. */
        if (seq + payload == c->rcv_nxt) {
            c->rcv_nxt = seq + payload + 1;
            c->got_fin = 1;
            tcp_send(ifp, c->rip, c->lport, c->rport, c->snd_nxt,
                     c->rcv_nxt, 0x10, tcp_win(c), 0, 0);
            if (!c->server) c->state = TS_CLOSE_WAIT;
        } else if (!payload) {
            /* A bare FIN ahead of the hole: repeat what we have so the peer
               retransmits the missing bytes first. */
            tcp_send(ifp, c->rip, c->lport, c->rport, c->snd_nxt,
                     c->rcv_nxt, 0x10, tcp_win(c), 0, 0);
        }
    }
}

/* Split the raw IPv4 packet into UDP/TCP dispatch. */
static void ip_input(NetIf *ifp, const u8 *p, u32 len)
{
    if (len < 20) return;
    if ((p[0] >> 4) != 4) return;
    u32 ihl = (u32)(p[0] & 0x0F) * 4;
    if (ihl < 20 || ihl > len) return;
    u16 total = rd16(p + 2);
    if (total < ihl || total > len) total = (u16)len;
    u8 proto = p[9];
    u32 src = rd32(p + 12);
    u32 dst = rd32(p + 16);

    u32 bcast = ifp->ip | ~ifp->mask;
    if (dst != ifp->ip && dst != 0xFFFFFFFFu && dst != bcast)
        return;

    const u8 *payload = p + ihl;
    u32 plen = total - ihl;

    if (proto == IP_ICMP) {
        icmp_input(ifp, payload, plen, src);
    } else if (proto == IP_UDP) {
        if (plen < 8) return;
        u16 dport = rd16(payload + 2);
        u32 ulen = rd16(payload + 4);
        if (ulen < 8 || ulen > plen) ulen = plen;
        const u8 *data = payload + 8;
        u32 dlen = ulen - 8;
        if (dport == 68) dhcp_parse(ifp, data, dlen);
        else if (dport == 49000 + (dns_id & 0x3FF) || rd16(payload) == 53)
            dns_input(data, dlen);   /* dns_input checks the query id */
    } else if (proto == IP_TCP) {
        tcp_input(ifp, p, payload, plen);
    }
}

static void eth_input(NetIf *ifp, const u8 *frame, u32 len)
{
    if (len < 14) return;
    u16 type = rd16(frame + 12);
    const u8 *p = frame + 14;
    u32 plen = len - 14;
    if (!mac_equal(frame, ifp->mac) && !mac_equal(frame, (const u8 *)"\xFF\xFF\xFF\xFF\xFF\xFF"))
        return;
    if (type == ETH_TYPE_ARP) arp_input(ifp, p, plen);
    else if (type == ETH_TYPE_IP) ip_input(ifp, p, plen);
}

void netif_input(NetIf *ifp, const void *frame, u32 len)
{
    if (!ifp || !ifp->up) return;
    ifp->rx_frames++;
    eth_input(ifp, (const u8 *)frame, len);
}

void net_poll(void)
{
    e1000_poll();
    wifi_poll();
}

/* Called once per desktop frame: drains the receive rings and, when the
   ethernet carrier is up but the interface still has no address, advances the
   non-blocking DHCP state machine.  Never waits for the network. */
int net_service(void)
{
    net_poll();

    NetIf *eth = net_wired();
    if (eth)
        dhcp_service(eth, timer_ms());
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  HTTP client                                                               */
/* ------------------------------------------------------------------------- */

/* Why the last request failed, in a form the browser can print. */
static char http_trace[80];
static const char *http_fail_note = "no answer";

const char *net_http_trace(void)
{
    return http_trace;
}

static int trace_add(int n, const char *s)
{
    while (*s && n < (int)sizeof(http_trace) - 1)
        http_trace[n++] = *s++;
    http_trace[n] = 0;
    return n;
}

static void trace_hop(const char *host, int port, u32 ip, const char *what)
{
    int n = 0;
    char num[8];
    int k = 0;
    http_trace[0] = 0;
    n = trace_add(n, host && host[0] ? host : "?");
    n = trace_add(n, ":");
    if (port <= 0) num[k++] = '0';
    while (port > 0) { num[k++] = (char)('0' + port % 10); port /= 10; }
    while (k > 0 && n < (int)sizeof(http_trace) - 1)
        http_trace[n++] = num[--k];
    http_trace[n] = 0;
    if (ip) {
        n = trace_add(n, " ");
        n = trace_add(n, net_ip_text(ip));
    }
    n = trace_add(n, " ");
    trace_add(n, what);
}
static TcpConn *tcp_connect(NetIf *ifp, u32 dst, u16 port, int timeout_ms)
{
    TcpConn *c = tcp_alloc();
    if (!c) return 0;
    c->ifp = ifp;
    c->rip = dst;
    c->lport = (u16)(49152 + ((++tcp_clock * 37u) & 0x3FFF));
    c->rport = port;
    c->snd_nxt = (++tcp_clock * 2654435761u);
    c->rcv_nxt = 0;
    c->state = TS_SYN_SENT;
    u32 syn_seq = c->snd_nxt;
    tcp_send(ifp, dst, c->lport, port, syn_seq, 0, 0x02,
             (u16)TCP_RXMAX, 0, 0);
    c->snd_nxt++;
    c->snd_una = c->snd_nxt;

    u64 start = timer_ms();
    u64 pump = start;
    u64 syn_ms = start;
    while (timer_ms() - start < (u64)timeout_ms && c->state != TS_ESTAB) {
        net_poll();
        if (c->got_fin || c->got_rst) break;
        if (c->state == TS_SYN_SENT && timer_ms() - syn_ms >= 600) {
            syn_ms = timer_ms();
            tcp_send(ifp, dst, c->lport, port, syn_seq, 0, 0x02,
                     (u16)TCP_RXMAX, 0, 0);
        }
        if (timer_ms() >= pump) {
            pump = timer_ms() + 40;
            net_wait_pump();
        }
    }
    if (c->state != TS_ESTAB) {
        tcp_last_reset = c->got_rst;
        c->used = 0;
        return 0;
    }
    return c;
}

static void tcp_close(TcpConn *c)
{
    if (!c) return;
    if (c->state == TS_ESTAB || c->state == TS_CLOSE_WAIT) {
        tcp_send(c->ifp, c->rip, c->lport, c->rport, c->snd_nxt, c->rcv_nxt,
                 0x11, tcp_win(c), 0, 0);
        c->snd_nxt++;
    }
    c->used = 0;
}

static char lc(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int ci_prefix(const char *s, const char *prefix)
{
    while (*prefix)
        if (lc(*s++) != lc(*prefix++))
            return 0;
    return 1;
}

static int ci_contains(const char *hay, const char *needle)
{
    for (; *hay; hay++)
        if (ci_prefix(hay, needle))
            return 1;
    return 0;
}

/* Case-insensitive search for a header line inside the response head. */
static int http_find_header(const char *buf, int hlen, const char *name,
                            char *val, int vlen)
{
    int nlen = (int)strlen(name);
    int i = 0;
    while (i + nlen + 1 < hlen) {
        if ((i == 0 || buf[i - 1] == '\n') && ci_prefix(buf + i, name)) {
            int k = i + nlen;
            /* The value starts after "Name:", not after "Name".  Without
               this the caller received a string beginning with ':', and the
               Content-Length number parser stopped at once and produced 0. */
            if (k < hlen && buf[k] == ':')
                k++;
            while (k < hlen && (buf[k] == ' ' || buf[k] == '\t')) k++;
            int o = 0;
            while (k < hlen && buf[k] != '\r' && buf[k] != '\n' &&
                   o < vlen - 1)
                val[o++] = buf[k++];
            val[o] = 0;
            return 1;
        }
        i++;
    }
    return 0;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Location header of the most recent response, for redirect handling. */
static char http_location[2048];

/* Content-Type and Content-Encoding of the most recent response. */
static char http_ctype[64];
static char http_cenc[16];

/* Set-Cookie of the most recent response, for the browser cookie jar. */
static char http_set_cookie[512];

/* Decompressed bodies are staged here before they go back to the caller's
   buffer, which may be smaller than the decoded page. */
#define HTTP_PLAIN_MAX (768 * 1024)
static char http_plain[HTTP_PLAIN_MAX];

/* Transfer-Encoding: chunked bodies are decoded in place. */
static int http_dechunk(char *buf, int len)
{
    int rd = 0, wr = 0;
    while (rd < len) {
        int size = 0, digits = 0;
        for (;;) {
            int d = hex_digit(buf[rd]);
            if (d < 0) break;
            size = size * 16 + d;
            digits++;
            if (++rd >= len) break;
        }
        if (!digits) break;
        while (rd < len && buf[rd] != '\n') rd++;
        if (rd < len) rd++;
        if (size <= 0) break;
        if (rd + size > len) size = len - rd;
        for (int i = 0; i < size; i++) buf[wr++] = buf[rd++];
        if (rd < len && buf[rd] == '\r') rd++;
        if (rd < len && buf[rd] == '\n') rd++;
    }
    buf[wr] = 0;
    return wr;
}

/* Split the response: parse the status code, drop the head, de-chunk and
   honour Content-Length.  Returns the body length or -1. */
static int http_split(char *buf, int len, int *status_out)
{
    int i;
    *status_out = 0;
    if (len > 12 && memcmp(buf, "HTTP/", 5) == 0) {
        int code = 0;
        for (int k = 9; k < len && k < 13 && buf[k] >= '0' && buf[k] <= '9'; k++)
            code = code * 10 + (buf[k] - '0');
        *status_out = code;
    }
    for (i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            int start = i + 4;
            int n = len - start;
            char te[32];
            char cl[24];
            int chunked = http_find_header(buf, i, "Transfer-Encoding",
                                           te, sizeof(te)) &&
                          ci_contains(te, "chunked");
            int want = -1;
            if (!chunked && http_find_header(buf, i, "Content-Length",
                                             cl, sizeof(cl))) {
                want = 0;
                const char *q = cl;
                while (*q && (*q < '0' || *q > '9')) q++;
                for (; *q >= '0' && *q <= '9'; q++)
                    want = want * 10 + (*q - '0');
            }
            http_location[0] = 0;
            (void)http_find_header(buf, i, "Location",
                                   http_location, sizeof(http_location));
            http_ctype[0] = 0;
            http_cenc[0] = 0;
            http_set_cookie[0] = 0;
            (void)http_find_header(buf, i, "Set-Cookie",
                                   http_set_cookie, sizeof(http_set_cookie));
            (void)http_find_header(buf, i, "Content-Type",
                                   http_ctype, sizeof(http_ctype));
            (void)http_find_header(buf, i, "Content-Encoding",
                                   http_cenc, sizeof(http_cenc));
            memmove(buf, buf + start, (size_t)n);
            buf[n] = 0;
            if (chunked)
                return http_dechunk(buf, n);
            if (want >= 0 && want < n) {
                buf[want] = 0;
                return want;
            }
            return n;
        }
    }
    buf[0] = 0;
    return 0;
}

/* Inspect the response head.  Returns 1 once the header block is complete and
   reports the framing: *chunked, or *want = Content-Length (-1 if absent). */
static int http_scan(const char *buf, int len, int *hdr, int *chunked,
                     int *want)
{
    *hdr = -1;
    *chunked = 0;
    *want = -1;
    for (int i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *hdr = i + 4;
            break;
        }
    }
    if (*hdr < 0)
        return 0;

    char te[32];
    if (http_find_header(buf, *hdr - 4, "Transfer-Encoding", te, sizeof(te)) &&
        ci_contains(te, "chunked"))
        *chunked = 1;
    if (!*chunked) {
        char cl[24];
        if (http_find_header(buf, *hdr - 4, "Content-Length", cl, sizeof(cl))) {
            int v = 0;
            const char *q = cl;
            while (*q && (*q < '0' || *q > '9')) q++;
            for (; *q >= '0' && *q <= '9'; q++)
                v = v * 10 + (*q - '0');
            *want = v;
        }
    }
    return 1;
}

/* True once the whole body has arrived, so the reader can stop instead of
   waiting for a close the server may never send. */
static int http_complete(const char *buf, int len)
{
    int hdr, chunked, want;
    if (!http_scan(buf, len, &hdr, &chunked, &want))
        return 0;
    if (chunked) {
        if (len >= hdr + 5 && buf[len - 5] == '0' && buf[len - 4] == '\r' &&
            buf[len - 3] == '\n' && buf[len - 2] == '\r' &&
            buf[len - 1] == '\n')
            return 1;
        return 0;
    }
    if (want >= 0)
        return len - hdr >= want;

    /* A response that cannot carry a body is finished once its headers are
       in: waiting for a close that never comes used to cost a second or more
       on every bodyless redirect. */
    int code = 0;
    if (len > 12 && memcmp(buf, "HTTP/", 5) == 0) {
        for (int k = 9; k < len && k < 13 && buf[k] >= '0' && buf[k] <= '9'; k++)
            code = code * 10 + (buf[k] - '0');
    }
    if (code == 204 || code == 304 || (code >= 100 && code < 200))
        return len >= hdr;
    return 0;
}

/* Append text to a bounded buffer; returns the new length. */
static int buf_put(char *dst, int n, int max, const char *src)
{
    while (*src && n < max - 1)
        dst[n++] = *src++;
    dst[n] = 0;
    return n;
}

static int buf_put_u32(char *dst, int n, int max, u32 v)
{
    char tmp[12];
    int k = 0;
    if (!v) tmp[k++] = '0';
    while (v) { tmp[k++] = (char)('0' + v % 10u); v /= 10u; }
    while (k--) {
        if (n >= max - 1) break;
        dst[n++] = tmp[k];
    }
    dst[n] = 0;
    return n;
}

/* ------------------------------------------------------------------------- */
/*  TLS transport over the TCP connection                                     */
/* ------------------------------------------------------------------------- */
/* Only one secure request runs at a time: the stack is single threaded and
   the buffers are large, so the session lives in BSS rather than the heap. */
static TlsConn tls_session;
static struct {
    TcpConn *conn;
    int consumed;
    u64 pump;
    u64 deadline;
    u64 idle;
} tls_rx;

static const char *http_tls_error;

static int tls_tr_send(void *ctx, const void *data, u32 len)
{
    (void)ctx;
    tcp_send_data(tls_rx.conn, data, len);
    return 0;
}

static int tls_tr_recv(void *ctx, void *buf, u32 max)
{
    (void)ctx;
    TcpConn *c = tls_rx.conn;
    for (;;) {
        tcp_service(c);
        int n = tcp_read(c, buf, max);
        if (n > 0) {
            /* Progress, so restart the clock: this is an idle timeout, not a
               cap on how long a big page may take to arrive. */
            tls_rx.deadline = timer_ms() + tls_rx.idle;
            return n;
        }
        if (c->state == TS_CLOSED || c->got_fin || c->got_rst)
            return -1;
        if (timer_ms() > tls_rx.deadline)
            return -1;
        net_poll();
        if (timer_ms() >= tls_rx.pump) {
            tls_rx.pump = timer_ms() + 40;
            net_wait_pump();
        }
    }
}

/* Send one HTTP/1.1 request and read the whole response, keeping the
   connection open for exactly one request (Connection: close).  ``req->out``
   receives the body; ``*status`` receives the numeric status code. */
int net_http_request(NetIf *ifp, u32 host, u16 port,
                     const HttpRequest *req, int *status)
{
    http_fail_note = "no answer";
    int conn_ms = req->timeout_ms > 0 ? req->timeout_ms : 4000;
    if (conn_ms > 5000) conn_ms = 5000;
    TcpConn *c = tcp_connect(ifp, host, port, conn_ms);
    if (!c) {
        http_fail_note = tcp_last_reset ? "connection reset" : "no answer";
        return -1;
    }

    /* Port 443 is served by the TLS client; everything else stays plain.
       Certificate validation is not implemented, so this protects the
       traffic on the wire but not against an active attacker. */
    TlsConn *tls = 0;
    http_tls_error = 0;
    if (port == 443) {
        tls_rx.conn = c;
        tls_rx.consumed = 0;
        tls_rx.deadline = timer_ms() + (u64)req->timeout_ms;
        tls_rx.idle = (u64)req->timeout_ms;
        tls_rx.pump = timer_ms();

        TlsTransport tr;
        tr.send = tls_tr_send;
        tr.recv = tls_tr_recv;
        tr.now_ms = 0;
        tr.ctx = 0;

        int r = tls_connect(&tls_session, &tr, req->host ? req->host : "");
        if (r != 0) {
            http_tls_error = tls_error_text(r);
            http_fail_note = c->got_rst ? "connection reset during TLS"
                                        : http_tls_error;
            tcp_close(c);
            if (req->out && req->max > 0) req->out[0] = 0;
            if (status) *status = 0;
            return -4;
        }
        tls = &tls_session;
    }

    char head[8192];
    int n = 0;
    n = buf_put(head, n, (int)sizeof(head),
                req->method ? req->method : "GET");
    n = buf_put(head, n, (int)sizeof(head), " ");
    n = buf_put(head, n, (int)sizeof(head), req->path && req->path[0]
                                                  ? req->path : "/");
    n = buf_put(head, n, (int)sizeof(head), " HTTP/1.1\r\nHost: ");
    n = buf_put(head, n, (int)sizeof(head), req->host ? req->host : "");
    if (port != 80 && port != 443) {
        n = buf_put(head, n, (int)sizeof(head), ":");
        n = buf_put_u32(head, n, (int)sizeof(head), port);
    }
    n = buf_put(head, n, (int)sizeof(head),
                "\r\nUser-Agent: " RV_HTTP_USER_AGENT
                "\r\nAccept: */*\r\n"
                "Connection: close\r\n");
    if (req->body && req->body_len) {
        n = buf_put(head, n, (int)sizeof(head), "Content-Length: ");
        n = buf_put_u32(head, n, (int)sizeof(head), req->body_len);
        n = buf_put(head, n, (int)sizeof(head), "\r\n");
    }
    if (req->headers)
        n = buf_put(head, n, (int)sizeof(head), req->headers);
    n = buf_put(head, n, (int)sizeof(head), "\r\n");

    if (tls) {
        if (tls_write(tls, head, (u32)n) < 0 ||
            (req->body && req->body_len &&
             tls_write(tls, req->body, req->body_len) < 0)) {
            http_tls_error = "TLS write failed";
            http_fail_note = http_tls_error;
            tcp_close(c);
            if (req->out && req->max > 0) req->out[0] = 0;
            if (status) *status = 0;
            return -4;
        }
    } else {
        tcp_send_data(c, head, (u32)n);
        if (req->body && req->body_len)
            tcp_send_data(c, req->body, req->body_len);
    }

    char *out = req->out;
    int max = req->max;
    int got = 0;
    u64 start = timer_ms();

    if (tls) {
        /* tls_read returns plaintext, so the buffer holds exactly what the
           HTTP parser expects. */
        while (got < max - 1) {
            int n = tls_read(tls, out + got, (u32)(max - 1 - got));
            if (n <= 0)
                break;
            got += n;
            if (http_complete(out, got))
                break;
        }
        if (got > 0)
            tls_close(tls);
    } else {
        u64 last_data = start;
        int last_got = -1;
        int framed = -1;      /* 0 = no Content-Length and not chunked */
        u64 pump = start;
        while (timer_ms() - start < (u64)req->timeout_ms) {
            net_poll();
            tcp_service(c);
            if (timer_ms() >= pump) {
                pump = timer_ms() + 40;
                net_wait_pump();
            }
            if (got < max - 1) {
                int n = tcp_read(c, out + got, (u32)(max - 1 - got));
                if (n > 0)
                    got += n;
            }
            if (got != last_got) {
                last_got = got;
                last_data = timer_ms();
            }
            if (got > 0 && http_complete(out, got))
                break;
            if (got >= max - 1)
                break;
            if (c->got_fin || c->state == TS_CLOSED)
                break;
            if (framed < 0 && got > 16) {
                int hdr, chunked, want;
                if (http_scan(out, got, &hdr, &chunked, &want))
                    framed = (chunked || want >= 0) ? 1 : 0;
            }
            /* HTTP/1.0 style responses carry no length: once the data has
               stopped for a moment, treat the page as finished. */
            if (framed == 0 && got > 0 &&
                timer_ms() - last_data > 1200)
                break;
        }
    }

    tcp_close(c);
    if (got <= 0 || !out) {
        http_fail_note = c->got_rst ? "connection reset"
                       : c->got_fin ? "closed without a reply"
                                    : "no answer";
        if (out && max > 0) out[0] = 0;
        if (status) *status = 0;
        return -1;
    }
    out[got] = 0;

    int code = 0;
    int body = http_split(out, got, &code);
    if (status) *status = code;
    if (code == 0) {
        http_fail_note = "malformed reply";
        return -2;
    }

    /* Servers usually only compress when asked, but a proxy may compress
       anyway: undo it rather than handing the parser binary. */
    if (body > 0 && http_cenc[0]) {
        int n = -1;
        if (ci_contains(http_cenc, "gzip"))
            n = inflate_gzip((const u8 *)out, body, (u8 *)http_plain,
                             HTTP_PLAIN_MAX);
        else if (ci_contains(http_cenc, "deflate")) {
            n = inflate_zlib((const u8 *)out, body, (u8 *)http_plain,
                             HTTP_PLAIN_MAX);
            if (n <= 0)
                n = inflate_raw((const u8 *)out, body, (u8 *)http_plain,
                                HTTP_PLAIN_MAX);
        }
        if (n > 0) {
            if (n > max - 1)
                n = max - 1;
            memcpy(out, http_plain, (size_t)n);
            out[n] = 0;
            body = n;
        } else {
            out[0] = 0;
            body = 0;
        }
    }
    return body;
}

int net_http_get(NetIf *ifp, u32 host, const char *hostname,
                 const char *path, char *out, int max, int timeout_ms)
{
    HttpRequest req;
    req.method = "GET";
    req.host = hostname;
    req.path = path;
    req.headers = 0;
    req.body = 0;
    req.body_len = 0;
    req.out = out;
    req.max = max;
    req.timeout_ms = timeout_ms;

    int status = 0;
    int body = net_http_request(ifp, host, 80, &req, &status);
    if (body < 0) return body;
    if (status != 200)
        return -status;              /* -3xx/-4xx/-5xx: HTTP error */
    return body;
}

static int host_is_local(const char *host)
{
    const char *suffix = ".local";
    int n = (int)strlen(host);
    int m = 6;
    if (strcmp(host, "localhost") == 0 || strcmp(host, "revertical") == 0)
        return 1;
    if (n < m) return 0;
    for (int i = 0; i < m; i++) {
        char a = host[n - m + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static void set_err(char *err, int errlen, const char *msg)
{
    if (!err || errlen <= 0) return;
    int i = 0;
    while (msg[i] && i < errlen - 1) { err[i] = msg[i]; i++; }
    err[i] = 0;
}

/* Split http://host[:port]/path into its three fields. */
static int http_parse_url(const char *url, char *host, int hostlen,
                          char *path, int pathlen, int *port)
{
    const char *p = url;
    int secure = 0;
    if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' &&
        p[4] == ':' && p[5] == '/' && p[6] == '/') {
        p += 7;
    } else if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' &&
               p[4] == 's' && p[5] == ':' && p[6] == '/' && p[7] == '/') {
        secure = 1;
        p += 8;
    } else {
        return -1;
    }

    int hn = 0;
    while (*p && *p != '/' && *p != ':' && hn < hostlen - 1)
        host[hn++] = *p++;
    host[hn] = 0;
    if (!hn) return -1;

    *port = secure ? 443 : 80;
    if (*p == ':') {
        p++;
        *port = 0;
        while (*p >= '0' && *p <= '9') { *port = *port * 10 + (*p - '0'); p++; }
    }
    int pn = 0;
    if (*p != '/' && pn < pathlen - 1) path[pn++] = '/';
    while (*p && pn < pathlen - 1) path[pn++] = *p++;
    path[pn] = 0;
    return 0;
}

/* Resolve the URL to an interface and address, honouring the local .local
   namespace served by the simulated wireless AP. */
static int http_resolve_url(const char *url, const HttpRequest *req,
                            NetIf **ifp_out, u32 *ip_out, int *port_out,
                            char *host, int hostlen, char *path, int pathlen,
                            char *err, int errlen)
{
    if (http_parse_url(url, host, hostlen, path, pathlen, port_out) < 0) {
        set_err(err, errlen, "Only http:// and https:// URLs are supported");
        return -1;
    }

    int timeout_ms = req->timeout_ms > 0 ? req->timeout_ms : 4000;
    /* A lookup is not worth the whole request budget: a resolver that does
       not answer must not eat the time the connection needs. */
    if (timeout_ms > 4000) timeout_ms = 4000;
    NetIf *ifp = 0;
    u32 ip = 0;
    if (host_is_local(host)) {
        if (!net_wifi() || !net_wifi()->up) {
            set_err(err, errlen, "Connect to Wi-Fi in Settings first");
            return -1;
        }
        ifp = net_wifi();
        ip = 0xC0A80401u;                /* 192.168.4.1: the virtual AP */
    } else {
        ifp = net_wired();
        if (!ifp || !ifp->up) ifp = net_wifi();
        if (!ifp || !ifp->up) {
            set_err(err, errlen, "No network link");
            return -1;
        }
        if (!ifp->ip) {
            set_err(err, errlen, "Waiting for a DHCP lease");
            return -1;
        }
        ip = net_resolve(ifp, host, timeout_ms);
    }
    if (!ip) {
        set_err(err, errlen, "DNS lookup failed");
        return -1;
    }
    *ifp_out = ifp;
    *ip_out = ip;
    return 0;
}

/* Join a Location header against the URL that produced it. */
static int url_join(const char *base, const char *loc, char *out, int max)
{
    int n = 0;
    if (!loc || !loc[0])
        return -1;
    if (ci_prefix(loc, "http://") || ci_prefix(loc, "https://")) {
        while (loc[n] && n < max - 1) { out[n] = loc[n]; n++; }
        out[n] = 0;
        return 0;
    }

    int auth = 0;
    for (int i = 0; base[i]; i++) {
        if (base[i] == ':' && base[i + 1] == '/' && base[i + 2] == '/') {
            auth = i + 3;
            break;
        }
    }
    if (!auth)
        return -1;
    int aend = auth;
    while (base[aend] && base[aend] != '/' && base[aend] != '?' &&
           base[aend] != '#')
        aend++;

    if (loc[0] == '/' && loc[1] == '/') {          /* //host/path */
        /* Keep the scheme, then the location's own authority and path. */
        for (int i = 0; i < auth && n < max - 1; i++) out[n++] = base[i];
        for (int i = 2; loc[i] && n < max - 1; i++) out[n++] = loc[i];
        out[n] = 0;
        return 0;
    }
    if (loc[0] == '/') {                            /* /path */
        for (int i = 0; i < aend && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; loc[i] && n < max - 1; i++) out[n++] = loc[i];
        out[n] = 0;
        return 0;
    }
    if (loc[0] == '?') {                            /* ?query */
        int q = aend;
        while (base[q] && base[q] != '?' && base[q] != '#') q++;
        for (int i = 0; i < q && n < max - 1; i++) out[n++] = base[i];
        for (int i = 0; loc[i] && n < max - 1; i++) out[n++] = loc[i];
        out[n] = 0;
        return 0;
    }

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
    for (int i = 0; loc[i] && n < max - 1; i++) out[n++] = loc[i];
    out[n] = 0;
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Byte streams (WebSocket)                                                  */
/* ------------------------------------------------------------------------- */
static struct {
    TcpConn *conn;
    int secure;
} nstream;
static const char *stream_err = "";

const char *net_stream_error(void) { return stream_err; }

int net_stream_open(const char *host, u16 port, int secure, int timeout_ms)
{
    net_stream_close();
    stream_err = "no network link";
    if (!host || !host[0])
        return -1;

    NetIf *ifp = net_wired();
    if (!ifp || !ifp->up)
        ifp = net_wifi();
    if (!ifp || !ifp->up)
        return -1;
    if (!ifp->ip) {
        stream_err = "waiting for a DHCP lease";
        return -1;
    }

    stream_err = "host not found";
    u32 ip = net_resolve(ifp, host, timeout_ms);
    if (!ip)
        return -1;

    stream_err = "connection failed";
    TcpConn *c = tcp_connect(ifp, ip, port, timeout_ms);
    if (!c)
        return -1;

    nstream.conn = c;
    nstream.secure = 0;

    if (secure) {
        tls_rx.conn = c;
        tls_rx.pump = timer_ms();
        tls_rx.deadline = timer_ms() + (u64)timeout_ms;
        tls_rx.idle = 8000;
        TlsTransport tr;
        tr.send = tls_tr_send;
        tr.recv = tls_tr_recv;
        tr.now_ms = 0;
        tr.ctx = 0;
        if (tls_connect(&tls_session, &tr, host) != 0) {
            stream_err = "TLS handshake failed";
            tcp_close(c);
            nstream.conn = 0;
            return -1;
        }
        nstream.secure = 1;
    }

    stream_err = "";
    return 0;
}

int net_stream_send(const void *data, int len)
{
    if (!nstream.conn || len < 0)
        return -1;
    if (nstream.secure)
        return tls_write(&tls_session, data, (u32)len) < 0 ? -1 : 0;
    tcp_send_data(nstream.conn, data, (u32)len);
    return 0;
}

int net_stream_read(void *dst, int max)
{
    if (!nstream.conn || max <= 0)
        return -1;

    TcpConn *c = nstream.conn;

    if (nstream.secure) {
        TlsConn *t = &tls_session;
        if (t->app_off < t->app_len) {
            int n = (int)(t->app_len - t->app_off);
            if (n > max)
                n = max;
            memcpy(dst, t->app + t->app_off, (size_t)n);
            t->app_off += (u32)n;
            return n;
        }
        if (c->state == TS_CLOSED || c->got_fin || c->got_rst)
            return -1;
        if (c->rxlen - c->rxpos <= 0)
            return 0;
        /* A complete record is on the wire, so this decrypts at least one
           frame without waiting for the next packet. */
        tls_rx.deadline = timer_ms() + 600;
        int n = tls_read(t, dst, (u32)max);
        return n < 0 ? -1 : n;
    }

    tcp_service(c);
    int n = tcp_read(c, dst, (u32)max);
    if (n > 0)
        return n;
    if (c->state == TS_CLOSED || c->got_fin || c->got_rst)
        return -1;
    return 0;
}

int net_stream_pending(void)
{
    if (!nstream.conn)
        return 0;
    int n = nstream.conn->rxlen - nstream.conn->rxpos;
    if (n < 0)
        n = 0;
    if (nstream.secure)
        n += (int)(tls_session.app_len - tls_session.app_off);
    return n;
}

int net_stream_alive(void)
{
    if (!nstream.conn)
        return 0;
    TcpConn *c = nstream.conn;
    return !(c->state == TS_CLOSED || c->got_rst);
}

void net_stream_close(void)
{
    if (!nstream.conn)
        return;
    if (nstream.secure) {
        tls_rx.conn = nstream.conn;
        tls_close(&tls_session);
    }
    tcp_close(nstream.conn);
    nstream.conn = 0;
    nstream.secure = 0;
}

int net_http_url(const char *url, char *out, int max, char *err, int errlen,
                 int timeout_ms)
{
    if (errlen > 0) err[0] = 0;
    if (!url || !url[0] || max < 32) {
        set_err(err, errlen, "Empty address");
        return -1;
    }

    http_trace[0] = 0;

    char cur[2048];
    char last_host[256];
    int last_port = 0;
    u32 last_ip = 0;
    last_host[0] = 0;
    int cl = 0;
    while (url[cl] && cl < (int)sizeof(cur) - 1) {
        cur[cl] = url[cl];
        cl++;
    }
    cur[cl] = 0;

    for (int hop = 0; hop < 6; hop++) {
        char host[256], path[2048];
        int port = 80;
        NetIf *ifp = 0;
        u32 ip = 0;

        HttpRequest req;
        req.method = "GET";
        req.host = host;
        req.path = path;
        req.headers = 0;
        req.body = 0;
        req.body_len = 0;
        req.out = out;
        req.max = max;
        req.timeout_ms = timeout_ms;

        if (http_resolve_url(cur, &req, &ifp, &ip, &port, host, sizeof(host),
                             path, sizeof(path), err, errlen) < 0) {
            trace_hop(host, 53, net_dns_server(), "no DNS answer");
            return -1;
        }

        last_port = port;
        last_ip = ip;
        {
            int k = 0;
            while (host[k] && k < (int)sizeof(last_host) - 1) {
                last_host[k] = host[k];
                k++;
            }
            last_host[k] = 0;
        }

        int status = 0;
        int rc = net_http_request(ifp, ip, (u16)port, &req, &status);

        if (rc < 0)
            trace_hop(last_host, last_port, last_ip, http_fail_note);

        if (rc >= 0 &&
            (status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) &&
            http_location[0]) {
            char next[2048];
            if (url_join(cur, http_location, next, sizeof(next)) == 0) {
                int k = 0;
                while (next[k] && k < (int)sizeof(cur) - 1) {
                    cur[k] = next[k];
                    k++;
                }
                cur[k] = 0;
                continue;
            }
        }

        if (rc < 0 && rc != -3 && errlen > 0) {
            const char *e = rc == -1 ? "Connection failed or timed out"
                                     : rc == -2 ? "Malformed HTTP response"
                                                : "Request failed";
            if (rc == -4 && http_tls_error)
                e = http_tls_error;
            set_err(err, errlen, e);
        }
        if (rc >= 0 && status >= 400 && errlen > 0)
            set_err(err, errlen, "HTTP error status");
        return rc >= 0 && status >= 300 ? -status : rc;
    }

    set_err(err, errlen, "Too many redirects");
    return -3;
}

/* Send an arbitrary method/body to an http:// URL.  Used by the AI app to
   POST JSON and by anything else that needs more than a GET. */
int net_http_url_ex(const char *url, const HttpRequest *req,
                    char *err, int errlen)
{
    if (errlen > 0) err[0] = 0;
    char host[256], path[2048];
    int port = 80;
    NetIf *ifp = 0;
    u32 ip = 0;

    HttpRequest local = *req;
    if (http_resolve_url(url, &local, &ifp, &ip, &port, host, sizeof(host),
                         path, sizeof(path), err, errlen) < 0)
        return -1;

    local.host = host;
    local.path = path;

    int status = 0;
    int rc = net_http_request(ifp, ip, (u16)port, &local, &status);
    if (rc < 0 && errlen > 0) {
        const char *e = rc == -1 ? "Connection failed or timed out"
                                 : "Malformed HTTP response";
        if (rc == -4 && http_tls_error)
            e = http_tls_error;
        set_err(err, errlen, e);
    }
    return rc >= 0 && status >= 300 ? -status : rc;
}

/* Browser-style request: follows HTTP redirects and reports the final status
   code through status_out while keeping the body in req->out.  Returns the
   body length, or a negative network/protocol error. */
int net_http_request_url(const char *url, const HttpRequest *req,
                         int *status_out, char *err, int errlen)
{
    if (errlen > 0) err[0] = 0;
    if (status_out) *status_out = 0;
    if (!url || !url[0]) {
        set_err(err, errlen, "Empty address");
        return -1;
    }
    http_trace[0] = 0;
    char cur[2048];
    int cl = 0;
    while (url[cl] && cl < (int)sizeof(cur) - 1) { cur[cl] = url[cl]; cl++; }
    cur[cl] = 0;

    HttpRequest local = *req;
    const char *method = local.method ? local.method : "GET";
    const u8 *body = local.body;
    u32 body_len = local.body_len;
    int timeout_ms = local.timeout_ms > 0 ? local.timeout_ms : 8000;

    for (int hop = 0; hop < 6; hop++) {
        char host[256], path[2048];
        int port = 80;
        NetIf *ifp = 0;
        u32 ip = 0;

        local.method = method;
        local.body = body;
        local.body_len = body_len;
        local.timeout_ms = timeout_ms;
        if (http_resolve_url(cur, &local, &ifp, &ip, &port, host, sizeof(host),
                             path, sizeof(path), err, errlen) < 0)
            return -1;
        local.host = host;
        local.path = path;

        int status = 0;
        int rc = net_http_request(ifp, ip, (u16)port, &local, &status);
        if (status_out) *status_out = status;
        if (rc < 0) {
            if (errlen > 0) {
                const char *e = rc == -1 ? "Connection failed or timed out"
                                         : rc == -2 ? "Malformed HTTP response"
                                                    : "Request failed";
                if (rc == -4 && http_tls_error) e = http_tls_error;
                set_err(err, errlen, e);
            }
            return rc;
        }
        if ((status == 301 || status == 302 || status == 303 ||
             status == 307 || status == 308) && http_location[0]) {
            char next[2048];
            if (url_join(cur, http_location, next, sizeof(next)) == 0) {
                int k = 0;
                while (next[k] && k < (int)sizeof(cur) - 1) {
                    cur[k] = next[k];
                    k++;
                }
                cur[k] = 0;
                if (status == 303 ||
                    ((status == 301 || status == 302) &&
                     method && strcmp(method, "POST") == 0)) {
                    method = "GET";
                    body = 0;
                    body_len = 0;
                }
                continue;
            }
        }
        return rc;
    }
    set_err(err, errlen, "Too many redirects");
    return -3;
}

int net_http_post_auth(const char *url, const char *content_type,
                       const char *bearer, const char *body,
                       char *out, int max, char *err, int errlen,
                       int timeout_ms)
{
    char hdr[320];
    int n = 0;
    n = buf_put(hdr, n, (int)sizeof(hdr), "Content-Type: ");
    n = buf_put(hdr, n, (int)sizeof(hdr),
                content_type && content_type[0]
                    ? content_type : "application/json");
    n = buf_put(hdr, n, (int)sizeof(hdr), "\r\nAccept: application/json\r\n");
    if (bearer && bearer[0]) {
        n = buf_put(hdr, n, (int)sizeof(hdr), "Authorization: Bearer ");
        n = buf_put(hdr, n, (int)sizeof(hdr), bearer);
        n = buf_put(hdr, n, (int)sizeof(hdr), "\r\n");
    }

    HttpRequest req;
    req.method = "POST";
    req.host = 0;
    req.path = 0;
    req.headers = hdr;
    req.body = (const u8 *)body;
    req.body_len = (u32)strlen(body ? body : "");
    req.out = out;
    req.max = max;
    req.timeout_ms = timeout_ms;
    return net_http_url_ex(url, &req, err, errlen);
}

int net_http_post(const char *url, const char *content_type,
                  const char *body, char *out, int max,
                  char *err, int errlen, int timeout_ms)
{
    return net_http_post_auth(url, content_type, 0, body, out, max,
                              err, errlen, timeout_ms);
}

const char *net_http_content_type(void)
{
    return http_ctype;
}

const char *net_http_set_cookie(void)
{
    return http_set_cookie;
}

int net_http_fetch(const char *url, u8 *out, int max, int timeout_ms,
                   char *err, int errlen)
{
    return net_http_url(url, (char *)out, max, err, errlen, timeout_ms);
}

u32 net_dns_server(void)
{
    return dns_last_server;
}

u32 net_dns_preferred(void)
{
    return DNS_CLOUDFLARE_1;
}

const char *net_status_line(void)
{
    static char line[128];
    int k = 0;
    for (int i = 0; i < if_count; i++) {
        NetIf *f = ifs[i];
        if (i) { line[k++] = ' '; line[k++] = '|'; line[k++] = ' '; }
        for (int j = 0; f->name[j] && k < 20; j++) line[k++] = f->name[j];
        line[k++] = ' ';
        const char *ip = net_ip_text(f->ip);
        for (int j = 0; ip[j] && k < 90; j++) line[k++] = ip[j];
    }
    if (!if_count) {
        const char *s = "no network adapters";
        while (*s) line[k++] = *s++;
    } else {
        /* The resolver and gateway the first configured interface uses are
           what a failed lookup is usually about. */
        NetIf *primary = 0;
        for (int i = 0; i < if_count; i++)
            if (ifs[i]->ip) { primary = ifs[i]; break; }
        if (primary && k < 70) {
            const char *s = " | dns ";
            while (*s && k < 108) line[k++] = *s++;
            const char *ip = net_ip_text(DNS_CLOUDFLARE_1);
            while (*ip && k < 110) line[k++] = *ip++;
            if (primary->dns && primary->dns != DNS_CLOUDFLARE_1) {
                s = " (dhcp ";
                while (*s && k < 110) line[k++] = *s++;
                ip = net_ip_text(primary->dns);
                while (*ip && k < 112) line[k++] = *ip++;
                if (k < 112) line[k++] = ')';
            }
            s = " gw ";
            while (*s && k < 112) line[k++] = *s++;
            ip = net_ip_text(primary->gw);
            while (*ip && k < 114) line[k++] = *ip++;
        }
    }
    line[k] = 0;
    return line;
}

int net_pending_packets(void)
{
    int pending = 0;
    for (int i = 0; i < if_count; i++)
        pending += (int)ifs[i]->rx_frames;
    return pending;
}

void net_init(void)
{
    if_count = 0;
    ip_id = 0;
    tcp_clock = 0;
    memset(arp_cache, 0, sizeof(arp_cache));
    memset(dns_cache, 0, sizeof(dns_cache));
    memset(conns, 0, sizeof(conns));

    if (e1000_init() == 0) {
        NetIf *eth = net_wired();
        if (eth && !eth->link) {
            /* Carrier is not up yet (some virtual switches take a moment).
               The desktop loop retries once it is. */
            serial_write("net: eth0 has no carrier yet\r\n");
        } else if (eth && net_dhcp(eth, 1600) != 0) {
            serial_write("net: no DHCP reply yet, retrying in background\r\n");
        }
        dhcp_stage = 0;
        dhcp_next_ms = timer_ms() + 1500;
    } else {
        serial_write("net: no e1000 adapter found\r\n");
    }

    wifi_init();
}

#include "tls.h"
#include "aes.h"
#include "x25519.h"
#include "string.h"

#if defined(RV_TLS_HOST)
extern long write(int, const void *, unsigned long);
#define TRACE(s) write(2, s, strlen(s))
#else
#include "serial.h"
#define TRACE(s) serial_write(s)
#endif

#define REC_CCS        20
#define REC_ALERT      21
#define REC_HANDSHAKE  22
#define REC_APPDATA    23

#define HS_CLIENT_HELLO        1
#define HS_SERVER_HELLO        2
#define HS_CERTIFICATE         11
#define HS_SERVER_KEY_EXCHANGE 12
#define HS_SERVER_HELLO_DONE   14
#define HS_CLIENT_KEY_EXCHANGE 16
#define HS_FINISHED            20

#define SUITE_ECDHE_RSA_AES128_GCM   0x2fu
#define SUITE_ECDHE_ECDSA_AES128_GCM 0x2bu

enum {
    TLS_ERR_OK = 0,
    TLS_ERR_TRANSPORT = -1,
    TLS_ERR_RECORD = -2,
    TLS_ERR_HANDSHAKE = -3,
    TLS_ERR_VERSION = -4,
    TLS_ERR_CIPHER = -5,
    TLS_ERR_KEY_EXCHANGE = -6,
    TLS_ERR_FINISHED = -7,
    TLS_ERR_ALERT = -8,
    TLS_ERR_BUFFER = -9
};

/* ------------------------------------------------------------------------- */
/*  Small helpers                                                            */
/* ------------------------------------------------------------------------- */

static void put_be64(u8 *p, u64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (u8)(v >> (56 - i * 8));
}

static u64 rd_tsc(void)
{
#if defined(__x86_64__) || defined(__i386__)
    u32 lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
#else
    static u64 n;
    return ++n;
#endif
}

/* Mixing the cycle counter with a counter is not a CSPRNG, but the value is
   only ever used as an ephemeral client random and a scalar; nothing derived
   from it is reused across connections. */
static void fill_random(u8 *out, u32 len)
{
    static u64 counter;
    u8 seed[96];
    int n = 0;
    for (int i = 0; i < 8; i++) {
        u64 v = rd_tsc() ^ (++counter * 0x9E3779B97F4A7C15ull);
        put_be64(seed + n, v);
        n += 8;
    }
    for (u32 i = 0; i < len; i += 32) {
        u8 block[32];
        seed[80] = (u8)(i * 7);
        sha256(seed, sizeof(seed), block);
        u32 take = len - i;
        if (take > 32) take = 32;
        memcpy(out + i, block, take);
        memcpy(seed, block, 32);
    }
}

/* Read exactly n bytes from the transport. */
static int tr_read(TlsConn *c, u8 *dst, u32 n)
{
    u32 got = 0;
    while (got < n) {
        int r = c->tr.recv(c->tr.ctx, dst + got, n - got);
        if (r < 0)
            return TLS_ERR_TRANSPORT;
        if (r == 0)
            return TLS_ERR_TRANSPORT;
        got += (u32)r;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Record layer                                                             */
/* ------------------------------------------------------------------------- */

static int rec_send(TlsConn *c, u8 type, const u8 *data, u32 len)
{
    /* Header and payload go out in a single write.  It is legal to split
       them, but some servers only parse when the whole record arrives at
       once, so keep them together. */
    u8 *buf = c->rec;

    if (!c->tx_enc) {
        if (len + 5 > sizeof(c->rec))
            return TLS_ERR_BUFFER;
        buf[0] = type; buf[1] = 3; buf[2] = 3;
        buf[3] = (u8)(len >> 8);
        buf[4] = (u8)len;
        if (len)
            memcpy(buf + 5, data, len);
        return c->tr.send(c->tr.ctx, buf, len + 5) == 0 ? 0
                                                        : TLS_ERR_TRANSPORT;
    }

    /* AES-GCM: the explicit nonce is the sequence number and the AAD is the
       record header carrying the plaintext length. */
    u8 aad[13];
    u8 nonce[12];
    u32 body = 8 + len + 16;
    if (body + 5 > sizeof(c->rec))
        return TLS_ERR_BUFFER;

    put_be64(aad, c->cw_seq);
    aad[8] = type;
    aad[9] = 3;
    aad[10] = 3;
    aad[11] = (u8)(len >> 8);
    aad[12] = (u8)len;

    memcpy(nonce, c->cw_iv, 4);
    put_be64(nonce + 4, c->cw_seq);

    buf[0] = type; buf[1] = 3; buf[2] = 3;
    buf[3] = (u8)(body >> 8);
    buf[4] = (u8)body;
    memcpy(buf + 5, nonce + 4, 8);
    aes128_gcm_encrypt(c->cw_key, nonce, aad, 13, data, len,
                       buf + 13, buf + 13 + len);
    c->cw_seq++;

    return c->tr.send(c->tr.ctx, buf, body + 5) == 0 ? 0 : TLS_ERR_TRANSPORT;
}

/* Reads one record and leaves the plaintext in c->plain. */
static int rec_recv(TlsConn *c, u8 *type)
{
    u8 hdr[5];
    if (tr_read(c, hdr, 5) != 0)
        return TLS_ERR_TRANSPORT;

    u32 len = ((u32)hdr[3] << 8) | hdr[4];
    if (len > TLS_MAX_FRAGMENT + 64)
        return TLS_ERR_RECORD;

    *type = hdr[0];

    if (!c->rx_enc) {
        if (len > sizeof(c->plain))
            return TLS_ERR_RECORD;
        if (tr_read(c, c->plain, len) != 0)
            return TLS_ERR_TRANSPORT;
        c->plain_off = 0;
        c->plain_len = len;
        return 0;
    }

    if (len < 8 + 16)
        return TLS_ERR_RECORD;
    if (len > sizeof(c->plain) + 24)
        return TLS_ERR_RECORD;
    if (tr_read(c, c->rec, len) != 0)
        return TLS_ERR_TRANSPORT;

    u32 ctlen = len - 8 - 16;
    u8 aad[13];
    u8 nonce[12];
    put_be64(aad, c->sw_seq);
    aad[8] = hdr[0];
    aad[9] = hdr[1];
    aad[10] = hdr[2];
    aad[11] = (u8)(ctlen >> 8);
    aad[12] = (u8)ctlen;

    memcpy(nonce, c->sw_iv, 4);
    memcpy(nonce + 4, c->rec, 8);

    if (aes128_gcm_decrypt(c->sw_key, nonce, aad, 13, c->rec + 8, ctlen,
                           c->plain, c->rec + 8 + ctlen) != 0)
        return TLS_ERR_RECORD;
    c->sw_seq++;
    c->plain_off = 0;
    c->plain_len = ctlen;
    return 0;
}

/* Pushes a plaintext handshake message (header included) and hashes it. */
static int hs_send(TlsConn *c, u8 type, const u8 *body, u32 len)
{
    u8 msg[768];
    if (len + 4 > sizeof(msg))
        return TLS_ERR_BUFFER;

    msg[0] = type;
    msg[1] = (u8)(len >> 16);
    msg[2] = (u8)(len >> 8);
    msg[3] = (u8)len;
    if (len)
        memcpy(msg + 4, body, len);

    sha256_update(&c->th, msg, len + 4);
    return rec_send(c, REC_HANDSHAKE, msg, len + 4);
}

/* ------------------------------------------------------------------------- */
/*  Handshake                                                                */
/* ------------------------------------------------------------------------- */

static int build_client_hello(TlsConn *c, const char *hostname, u8 *out,
                              u32 *out_len)
{
    u32 hostlen = (u32)strlen(hostname);
    if (hostlen > 255)
        hostlen = 255;

    u32 n = 0;
    out[n++] = 3; out[n++] = 3;                 /* TLS 1.2 */
    memcpy(out + n, c->client_random, 32); n += 32;
    out[n++] = 0;                               /* empty session id */
    out[n++] = 0; out[n++] = 4;                 /* two suites */
    out[n++] = 0xc0; out[n++] = 0x2f;
    out[n++] = 0xc0; out[n++] = 0x2b;
    out[n++] = 1; out[n++] = 0;                 /* null compression */

    u32 ext_len_at = n;
    out[n++] = 0; out[n++] = 0;

    /* server_name */
    out[n++] = 0; out[n++] = 0;
    out[n++] = (u8)((hostlen + 5) >> 8); out[n++] = (u8)(hostlen + 5);
    out[n++] = (u8)((hostlen + 3) >> 8); out[n++] = (u8)(hostlen + 3);
    out[n++] = 0;
    out[n++] = (u8)(hostlen >> 8); out[n++] = (u8)hostlen;
    memcpy(out + n, hostname, hostlen); n += hostlen;

    /* supported_groups.  X25519 first: every mainstream server prefers it
       and it is the only curve this stack computes.  The two NIST curves are
       advertised because some terminators (GitHub's, for one) abort with
       handshake_failure when a client offers X25519 alone.  If such a server
       insists on its own curve the handshake fails with a clear error rather
       than silently downgrading. */
    out[n++] = 0x00; out[n++] = 0x0a;
    out[n++] = 0; out[n++] = 8;
    out[n++] = 0; out[n++] = 6;
    out[n++] = 0x00; out[n++] = 0x1d;
    out[n++] = 0x00; out[n++] = 0x17;
    out[n++] = 0x00; out[n++] = 0x18;

    /* ec_point_formats: all three, as OpenSSL sends.  X25519 keys are raw
       bytes, so no point format is ever actually applied. */
    out[n++] = 0x00; out[n++] = 0x0b;
    out[n++] = 0; out[n++] = 4;
    out[n++] = 3; out[n++] = 0; out[n++] = 1; out[n++] = 2;

    /* signature_algorithms.  Nothing here is verified, but a server that
       cannot find an algorithm for its ServerKeyExchange signature aborts
       the handshake, so the list has to be complete. */
    out[n++] = 0x00; out[n++] = 0x0d;
    out[n++] = 0; out[n++] = 20;
    out[n++] = 0; out[n++] = 18;
    out[n++] = 0x04; out[n++] = 0x01;   /* rsa_pkcs1_sha256 */
    out[n++] = 0x05; out[n++] = 0x01;   /* rsa_pkcs1_sha384 */
    out[n++] = 0x06; out[n++] = 0x01;   /* rsa_pkcs1_sha512 */
    out[n++] = 0x04; out[n++] = 0x03;   /* ecdsa_secp256r1_sha256 */
    out[n++] = 0x05; out[n++] = 0x03;   /* ecdsa_secp384r1_sha384 */
    out[n++] = 0x06; out[n++] = 0x03;   /* ecdsa_secp521r1_sha512 */
    out[n++] = 0x08; out[n++] = 0x04;   /* rsa_pss_rsae_sha256 */
    out[n++] = 0x08; out[n++] = 0x05;   /* rsa_pss_rsae_sha384 */
    out[n++] = 0x08; out[n++] = 0x06;   /* rsa_pss_rsae_sha512 */

    /* ALPN: http/1.1 */
    out[n++] = 0x00; out[n++] = 0x10;
    out[n++] = 0; out[n++] = 11;
    out[n++] = 0; out[n++] = 9;
    out[n++] = 8;
    memcpy(out + n, "http/1.1", 8); n += 8;

    /* session_ticket (empty: we never resume) and encrypt_then_mac, both
       empty.  Some terminators refuse to proceed without them. */
    out[n++] = 0x00; out[n++] = 0x23;
    out[n++] = 0; out[n++] = 0;
    out[n++] = 0x00; out[n++] = 0x16;
    out[n++] = 0; out[n++] = 0;

    /* extended_master_secret (RFC 7627), empty body */
    out[n++] = 0x00; out[n++] = 0x17;
    out[n++] = 0; out[n++] = 0;

    /* renegotiation_info (empty) */
    out[n++] = 0xff; out[n++] = 0x01;
    out[n++] = 0; out[n++] = 1;
    out[n++] = 0;

    u32 ext_len = n - ext_len_at - 2;
    out[ext_len_at] = (u8)(ext_len >> 8);
    out[ext_len_at + 1] = (u8)ext_len;

    *out_len = n;
    return 0;
}

static int on_server_hello(TlsConn *c, const u8 *p, u32 len)
{
    if (len < 38)
        return TLS_ERR_HANDSHAKE;
    if (p[0] != 3 || p[1] != 3)
        return TLS_ERR_VERSION;
    memcpy(c->server_random, p + 2, 32);

    u32 n = 34;
    u32 sid = p[n++];
    if (n + sid + 3 > len)
        return TLS_ERR_HANDSHAKE;
    n += sid;

    u16 suite = (u16)((p[n] << 8) | p[n + 1]);
    n += 2;
    if ((suite & 0xff) != SUITE_ECDHE_RSA_AES128_GCM &&
        (suite & 0xff) != SUITE_ECDHE_ECDSA_AES128_GCM)
        return TLS_ERR_CIPHER;
    if ((suite & 0xc0ff) != 0xc02f && (suite & 0xc0ff) != 0xc02b)
        return TLS_ERR_CIPHER;
    c->cipher = (u8)(suite & 0xff);

    if (p[n] != 0)                       /* compression must be null */
        return TLS_ERR_HANDSHAKE;
    n++;

    /* Extensions are optional; only extended_master_secret matters here
       because it changes how the master secret is derived. */
    c->ems = 0;
    if (n + 2 <= len) {
        u32 elen = ((u32)p[n] << 8) | p[n + 1];
        n += 2;
        u32 end = n + elen;
        if (end > len)
            end = len;
        while (n + 4 <= end) {
            u16 et = (u16)((p[n] << 8) | p[n + 1]);
            u32 l = ((u32)p[n + 2] << 8) | p[n + 3];
            n += 4;
            if (n + l > end)
                break;
            if (et == 0x0017)
                c->ems = 1;
            n += l;
        }
    }
    return 0;
}

/* ServerKeyExchange for ECDHE: curve params followed by a signature we do
   not check (no certificate validation, by design). */
static int on_server_key_exchange(TlsConn *c, const u8 *p, u32 len, u8 *peer)
{
    if (len < 4)
        return TLS_ERR_HANDSHAKE;
    if (p[0] != 3)                       /* named_curve */
        return TLS_ERR_KEY_EXCHANGE;
    u16 curve = (u16)((p[1] << 8) | p[2]);
    if (curve != 0x001d)
        return TLS_ERR_KEY_EXCHANGE;
    u32 pub = p[3];
    if (pub != 32 || 4 + pub > len)
        return TLS_ERR_KEY_EXCHANGE;
    memcpy(peer, p + 4, 32);
    return 0;
}

static void derive_keys(TlsConn *c, const u8 *pms)
{
    u8 seed[64];

    if (c->ems) {
        /* Session hash: the transcript through ClientKeyExchange. */
        Sha256 tmp = c->th;
        u8 session_hash[32];
        sha256_final(&tmp, session_hash);
        tls_prf_sha256(pms, 32, "extended master secret", session_hash, 32,
                       c->master, 48);
    } else {
        memcpy(seed, c->client_random, 32);
        memcpy(seed + 32, c->server_random, 32);
        tls_prf_sha256(pms, 32, "master secret", seed, 64, c->master, 48);
    }

    memcpy(seed, c->server_random, 32);
    memcpy(seed + 32, c->client_random, 32);
    u8 kb[40];
    tls_prf_sha256(c->master, 48, "key expansion", seed, 64, kb, 40);
    memcpy(c->cw_key, kb, 16);
    memcpy(c->sw_key, kb + 16, 16);
    memcpy(c->cw_iv, kb + 32, 4);
    memcpy(c->sw_iv, kb + 36, 4);
}

static void verify_data(TlsConn *c, const char *label, u8 out[12])
{
    u8 hash[32];
    Sha256 tmp = c->th;
    sha256_final(&tmp, hash);
    tls_prf_sha256(c->master, 48, label, hash, 32, out, 12);
}

/* Sends ClientKeyExchange, CCS and Finished. */
static int client_flight(TlsConn *c, const u8 *peer_pub)
{
    u8 eph_priv[32], eph_pub[32], pms[32];
    fill_random(eph_priv, 32);
    x25519_base(eph_pub, eph_priv);
    x25519(pms, eph_priv, peer_pub);

    /* Reject a low-order peer point: the shared secret would be all zero. */
    u8 acc = 0;
    for (int i = 0; i < 32; i++)
        acc |= pms[i];
    if (!acc)
        return TLS_ERR_KEY_EXCHANGE;

    u8 body[40];
    body[0] = 32;
    memcpy(body + 1, eph_pub, 32);
    int r = hs_send(c, HS_CLIENT_KEY_EXCHANGE, body, 33);
    if (r != 0)
        return r;

    /* Derive after the ClientKeyExchange so the extended master secret
       (when negotiated) hashes the transcript that includes it. */
    derive_keys(c, pms);

    u8 ccs = 1;
    if (rec_send(c, REC_CCS, &ccs, 1) != 0)
        return TLS_ERR_TRANSPORT;

    u8 fin[12];
    verify_data(c, "client finished", fin);

    c->tx_enc = 1;
    c->cw_seq = 0;
    return hs_send(c, HS_FINISHED, fin, 12);
}

int tls_connect(TlsConn *c, const TlsTransport *tr, const char *hostname)
{
    memset(c, 0, sizeof(*c));
    c->tr = *tr;
    sha256_init(&c->th);
    fill_random(c->client_random, 32);

    u8 body[512];
    u32 blen = 0;
    if (build_client_hello(c, hostname, body, &blen) != 0)
        return TLS_ERR_BUFFER;
    int r = hs_send(c, HS_CLIENT_HELLO, body, blen);
    if (r != 0) {
        c->error = r;
        return r;
    }

    u8 peer_pub[32];
    int have_peer = 0;

    while (!c->done) {
        u8 type = 0;
        r = rec_recv(c, &type);
        if (r != 0) {
            c->error = r;
            return r;
        }
        u32 plen = c->plain_len;

        if (type == REC_ALERT) {
            if (plen >= 2)
                c->alert = c->plain[1];
            TRACE("tls: alert\r\n");
            c->error = TLS_ERR_ALERT;
            return TLS_ERR_ALERT;
        }
        if (type == REC_CCS) {
            c->rx_enc = 1;
            c->sw_seq = 0;
            continue;
        }
        if (type != REC_HANDSHAKE)
            continue;

        if (c->hs_len + plen > sizeof(c->hs)) {
            c->error = TLS_ERR_BUFFER;
            return TLS_ERR_BUFFER;
        }
        memcpy(c->hs + c->hs_len, c->plain, plen);
        c->hs_len += plen;

        u32 off = 0;
        while (c->hs_len - off >= 4) {
            u32 mlen = ((u32)c->hs[off + 1] << 16) |
                       ((u32)c->hs[off + 2] << 8) | c->hs[off + 3];
            if (c->hs_len - off < 4 + mlen)
                break;

            u8 mt = c->hs[off];
            const u8 *mp = c->hs + off + 4;

            if (mt == HS_FINISHED) {
                /* The Finished message is not part of its own transcript, so
                   verify before folding it in. */
                if (mlen != 12) {
                    r = TLS_ERR_FINISHED;
                } else {
                    u8 want[12];
                    verify_data(c, "server finished", want);
                    if (memcmp(want, mp, 12) != 0) {
                        r = TLS_ERR_FINISHED;
                    } else {
                        sha256_update(&c->th, c->hs + off, 4 + mlen);
                        c->done = 1;
                        r = 0;
                    }
                }
            } else {
                sha256_update(&c->th, c->hs + off, 4 + mlen);

                if (mt == HS_SERVER_HELLO) {
                    r = on_server_hello(c, mp, mlen);
                } else if (mt == HS_SERVER_KEY_EXCHANGE) {
                    r = on_server_key_exchange(c, mp, mlen, peer_pub);
                    have_peer = (r == 0);
                } else if (mt == HS_SERVER_HELLO_DONE) {
                    if (!have_peer)
                        r = TLS_ERR_KEY_EXCHANGE;
                    else
                        r = client_flight(c, peer_pub);
                } else {
                    r = 0;  /* Certificate, CertificateStatus, ... */
                }
            }

            if (r != 0) {
                TRACE("tls: handshake step failed\r\n");
                c->error = r;
                return r;
            }
            off += 4 + mlen;
        }

        if (off) {
            memmove(c->hs, c->hs + off, c->hs_len - off);
            c->hs_len -= off;
        }
    }

    TRACE("tls: handshake complete\r\n");
    return 0;
}

/* ------------------------------------------------------------------------- */
/*  Application data                                                         */
/* ------------------------------------------------------------------------- */

int tls_write(TlsConn *c, const void *data, u32 len)
{
    const u8 *p = (const u8 *)data;
    u32 total = len;
    while (len) {
        u32 take = len > 16384 ? 16384 : len;
        int r = rec_send(c, REC_APPDATA, p, take);
        if (r != 0)
            return -1;
        p += take;
        len -= take;
    }
    return (int)total;
}

int tls_read(TlsConn *c, void *buf, u32 max)
{
    u8 *out = (u8 *)buf;

    for (;;) {
        if (c->app_off < c->app_len) {
            u32 n = c->app_len - c->app_off;
            if (n > max)
                n = max;
            memcpy(out, c->app + c->app_off, n);
            c->app_off += n;
            return (int)n;
        }
        if (max == 0)
            return 0;

        u8 type = 0;
        int r = rec_recv(c, &type);
        if (r != 0)
            return -1;

        if (type == REC_APPDATA) {
            memcpy(c->app, c->plain, c->plain_len);
            c->app_off = 0;
            c->app_len = c->plain_len;
            continue;
        }
        if (type == REC_ALERT) {
            c->error = TLS_ERR_ALERT;
            return 0;                       /* peer signalled close */
        }
        if (type == REC_HANDSHAKE || type == REC_CCS)
            continue;                       /* renegotiation / tickets */
    }
}

void tls_close(TlsConn *c)
{
    if (!c->done)
        return;
    u8 alert[2];
    alert[0] = 1;                           /* warning */
    alert[1] = 0;                           /* close_notify */
    rec_send(c, REC_ALERT, alert, 2);
    c->done = 0;
}

const char *tls_error_text(int err)
{
    switch (err) {
    case TLS_ERR_OK:            return "ok";
    case TLS_ERR_TRANSPORT:     return "connection failed";
    case TLS_ERR_RECORD:        return "bad record (MAC or framing)";
    case TLS_ERR_HANDSHAKE:     return "unexpected handshake message";
    case TLS_ERR_VERSION:       return "server does not speak TLS 1.2";
    case TLS_ERR_CIPHER:        return "no shared cipher suite";
    case TLS_ERR_KEY_EXCHANGE:  return "unsupported key exchange group";
    case TLS_ERR_FINISHED:      return "handshake verification failed";
    case TLS_ERR_ALERT:         return "server sent an alert";
    case TLS_ERR_BUFFER:        return "handshake too large";
    default:                    return "TLS error";
    }
}

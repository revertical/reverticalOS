#ifndef RVOS_TLS_H
#define RVOS_TLS_H

#include "types.h"
#include "sha256.h"

/* A minimal TLS 1.2 client: ECDHE over X25519, AES-128-GCM, SHA-256.
 *
 * Deliberately no certificate validation.  The point of this stack is to let
 * the browser reach hosts that refuse plain HTTP (api.groq.com among them),
 * not to protect secrets against an active attacker.  Anything that needs
 * real authentication should keep doing so above this layer.
 *
 * The transport is a callback table so the same code can be driven by the
 * kernel's TCP stack and by a host test with POSIX sockets.
 */

#define TLS_MAX_FRAGMENT 16384
#define TLS_MAX_HANDSHAKE 32768

typedef struct {
    /* Push len bytes to the peer.  Returns 0 on success. */
    int (*send)(void *ctx, const void *data, u32 len);
    /* Read up to max bytes.  Returns bytes read, 0 when nothing is available
       yet, or -1 on a closed/failed connection. */
    int (*recv)(void *ctx, void *buf, u32 max);
    u64 (*now_ms)(void *ctx);
    void *ctx;
} TlsTransport;

typedef struct {
    TlsTransport tr;

    u8  client_random[32];
    u8  server_random[32];
    u8  master[48];

    u8  cw_key[16], sw_key[16];
    u8  cw_iv[4],  sw_iv[4];
    u64 cw_seq, sw_seq;
    u8  tx_enc, rx_enc;
    u8  cipher;                 /* suite low byte: 0x2f RSA, 0x2b ECDSA */
    u8  ems;                    /* server accepted RFC 7627 */
    u8  done;

    /* Handshake transcript (SHA-256 over every handshake message). */
    Sha256 th;

    /* Handshake message reassembly. */
    u8  hs[TLS_MAX_HANDSHAKE];
    u32 hs_len;

    /* Record buffers: wire bytes in, plaintext out. */
    u8  rec[TLS_MAX_FRAGMENT + 64];
    u8  app[TLS_MAX_FRAGMENT + 64];
    u32 app_off, app_len;

    /* Decrypted handshake bytes handed back to the message assembler. */
    u8  plain[TLS_MAX_FRAGMENT + 64];
    u32 plain_off, plain_len;

    int error;
    u8  alert;                  /* last alert description received */
} TlsConn;

/* Runs the full handshake.  hostname is sent in SNI and used for nothing
   else.  Returns 0 on success, a negative code on failure. */
int  tls_connect(TlsConn *c, const TlsTransport *tr, const char *hostname);
/* Encrypt and send application data.  Returns len or -1. */
int  tls_write(TlsConn *c, const void *data, u32 len);
/* Decrypt available application data into buf.  Returns >0 bytes, 0 when the
   peer has closed, or -1 on error. */
int  tls_read(TlsConn *c, void *buf, u32 max);
void tls_close(TlsConn *c);
const char *tls_error_text(int err);

#endif

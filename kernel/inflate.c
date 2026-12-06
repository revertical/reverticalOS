/* DEFLATE decompressor.

   Bit-oriented, table-free Huffman decoding: the canonical code is rebuilt
   into a first-code/offset pair per length, which is plenty fast for the
   page sizes this kernel deals with and needs no tables to allocate. */

#include "inflate.h"
#include "string.h"

typedef struct {
    const u8 *in;
    int inlen;
    int inpos;
    u32 bitbuf;
    int bitcnt;
    u8 *out;
    int outlen;
    int outcap;
    int err;
} Inf;

static int inf_byte(Inf *s)
{
    if (s->inpos >= s->inlen) {
        s->err = 1;
        return 0;
    }
    return s->in[s->inpos++];
}

static u32 inf_bits(Inf *s, int need)
{
    u32 v;
    while (s->bitcnt < need) {
        s->bitbuf |= (u32)inf_byte(s) << s->bitcnt;
        s->bitcnt += 8;
    }
    v = s->bitbuf & ((1u << need) - 1u);
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return v;
}

/* Canonical Huffman table: counts per length plus symbols ordered by code. */
typedef struct {
    u16 count[16];
    u16 sym[288];
} Huff;

static void huff_build(Huff *h, const u8 *lens, int n)
{
    u16 offs[16];
    int i;
    memset(h, 0, sizeof(*h));
    for (i = 0; i < n; i++)
        h->count[lens[i]]++;
    h->count[0] = 0;
    offs[0] = 0;
    offs[1] = 0;
    for (i = 1; i < 15; i++)
        offs[i + 1] = (u16)(offs[i] + h->count[i]);
    for (i = 0; i < n; i++)
        if (lens[i])
            h->sym[offs[lens[i]]++] = (u16)i;
}

static int huff_decode(Inf *s, const Huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)inf_bits(s, 1);
        int count = h->count[len];
        if (code - first < count)
            return h->sym[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
        if (s->err)
            return -1;
    }
    return -1;
}

static void inf_put(Inf *s, u8 v)
{
    if (s->outlen >= s->outcap) {
        s->err = 1;
        return;
    }
    s->out[s->outlen++] = v;
}

static int inf_stored(Inf *s)
{
    s->bitbuf = 0;
    s->bitcnt = 0;
    int lo = inf_byte(s), hi = inf_byte(s);
    int n = lo | (hi << 8);
    int nlo = inf_byte(s), nhi = inf_byte(s);
    if ((n ^ 0xFFFF) != (nlo | (nhi << 8))) {
        s->err = 1;
        return -1;
    }
    while (n-- > 0 && !s->err)
        inf_put(s, (u8)inf_byte(s));
    return 0;
}

static const u16 len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const u8 len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};
static const u16 dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
    8193, 12289, 16385, 24577
};
static const u8 dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

static int inf_block(Inf *s, const Huff *lit, const Huff *dist)
{
    for (;;) {
        int sym = huff_decode(s, lit);
        if (sym < 0 || s->err)
            return -1;
        if (sym < 256) {
            inf_put(s, (u8)sym);
            continue;
        }
        if (sym == 256)
            return 0;
        sym -= 257;
        if (sym >= 29)
            return -1;
        int length = len_base[sym] + (int)inf_bits(s, len_extra[sym]);
        int dsym = huff_decode(s, dist);
        if (dsym < 0 || dsym >= 30)
            return -1;
        int d = dist_base[dsym] + (int)inf_bits(s, dist_extra[dsym]);
        if (d > s->outlen)
            return -1;
        for (int i = 0; i < length; i++)
            inf_put(s, s->out[s->outlen - d]);
        if (s->err)
            return -1;
    }
}

static int inf_dynamic(Inf *s)
{
    static const u8 order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    u8 lens[320];
    Huff lit, dist;

    int nlen = (int)inf_bits(s, 5) + 257;
    int ndist = (int)inf_bits(s, 5) + 1;
    int ncode = (int)inf_bits(s, 4) + 4;
    if (nlen > 286 || ndist > 30)
        return -1;

    memset(lens, 0, sizeof(lens));
    for (int i = 0; i < ncode; i++)
        lens[order[i]] = (u8)inf_bits(s, 3);
    huff_build(&lit, lens, 19);

    int have = 0;
    while (have < nlen + ndist) {
        int sym = huff_decode(s, &lit);
        if (sym < 0 || s->err)
            return -1;
        if (sym < 16) {
            lens[have++] = (u8)sym;
            continue;
        }
        int rep, val = 0;
        if (sym == 16) {
            if (have == 0) return -1;
            val = lens[have - 1];
            rep = 3 + (int)inf_bits(s, 2);
        } else if (sym == 17) {
            rep = 3 + (int)inf_bits(s, 3);
        } else {
            rep = 11 + (int)inf_bits(s, 7);
        }
        if (have + rep > nlen + ndist)
            return -1;
        while (rep-- > 0)
            lens[have++] = (u8)val;
    }

    huff_build(&lit, lens, nlen);
    huff_build(&dist, lens + nlen, ndist);
    return inf_block(s, &lit, &dist);
}

static int inf_fixed(Inf *s)
{
    u8 lens[288];
    Huff lit, dist;
    for (int i = 0; i < 144; i++) lens[i] = 8;
    for (int i = 144; i < 256; i++) lens[i] = 9;
    for (int i = 256; i < 280; i++) lens[i] = 7;
    for (int i = 280; i < 288; i++) lens[i] = 8;
    huff_build(&lit, lens, 288);
    for (int i = 0; i < 30; i++) lens[i] = 5;
    huff_build(&dist, lens, 30);
    return inf_block(s, &lit, &dist);
}

int inflate_raw(const u8 *src, int len, u8 *dst, int cap)
{
    Inf s;
    memset(&s, 0, sizeof(s));
    s.in = src;
    s.inlen = len;
    s.out = dst;
    s.outcap = cap;

    int last = 0;
    while (!last && !s.err) {
        last = (int)inf_bits(&s, 1);
        int type = (int)inf_bits(&s, 2);
        if (s.err)
            break;
        if (type == 0)
            inf_stored(&s);
        else if (type == 1)
            inf_fixed(&s);
        else if (type == 2)
            inf_dynamic(&s);
        else
            return -1;
    }
    if (s.err)
        return -1;
    return s.outlen;
}

int inflate_zlib(const u8 *src, int len, u8 *dst, int cap)
{
    if (len < 2)
        return -1;
    int cmf = src[0], flg = src[1];
    if ((cmf & 0x0F) != 8)                  /* deflate */
        return -1;
    if (((cmf << 8) | flg) % 31 != 0)
        return -1;
    if (flg & 0x20)                         /* preset dictionary */
        return -1;
    return inflate_raw(src + 2, len - 2, dst, cap);
}

/* Gzip: a deflate stream behind a 10-byte header with optional extra,
   filename and comment fields. */
int inflate_gzip(const u8 *src, int len, u8 *dst, int cap)
{
    if (len < 18 || src[0] != 0x1F || src[1] != 0x8B || src[2] != 8)
        return -1;
    int flg = src[3];
    int p = 10;
    if (flg & 0x04) {                       /* FEXTRA */
        if (p + 2 > len)
            return -1;
        int xlen = src[p] | (src[p + 1] << 8);
        p += 2 + xlen;
    }
    if (flg & 0x08) {                       /* FNAME */
        while (p < len && src[p]) p++;
        p++;
    }
    if (flg & 0x10) {                       /* FCOMMENT */
        while (p < len && src[p]) p++;
        p++;
    }
    if (flg & 0x02)                         /* FHCRC */
        p += 2;
    if (p < 0 || p >= len - 8)
        return -1;
    return inflate_raw(src + p, len - p, dst, cap);
}

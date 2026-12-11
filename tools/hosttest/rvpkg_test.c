/* Host test for the .rvpkg header/table parser.
 *
 * Compiles kernel/rvpkg.c with RVPKG_NO_INSTALL so no volume is needed, then
 * feeds it a small package and a set of damaged variants.  The packer itself
 * is tools/rvpkg.py; this checks the reader half of the contract.
 */

#include "types.h"
#include "rvpkg.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(const char *name, int ok)
{
    printf("%-32s %s\n", name, ok ? "ok" : "FAIL");
    if (!ok)
        failures++;
}

static void w16(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void w32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static int add_entry(u8 *table, u32 pos, const char *path, u32 type,
                     u32 offset, u32 size, u32 crc)
{
    u32 len = (u32)strlen(path);
    w16(table + pos, len);
    table[pos + 2] = (u8)type;
    table[pos + 3] = 0;
    w32(table + pos + 4, offset);
    w32(table + pos + 8, size);
    w32(table + pos + 12, crc);
    memcpy(table + pos + 16, path, len);
    u32 pad = ((len + 3u) & ~3u) - len;
    memset(table + pos + 16 + len, 0, pad);
    return (int)(16 + len + pad);
}

/* Build "System/hello.txt" (5 bytes) and its directory into buf. */
static u32 make_pkg(u8 *buf)
{
    memset(buf, 0, 1024);
    memcpy(buf, "RVOSPKG\0", 8);
    u8 *table = buf + 256;
    u32 tlen = 0;
    tlen += (u32)add_entry(table, tlen, "System", 1, 0, 0, 0);
    tlen += (u32)add_entry(table, tlen, "System/hello.txt", 0, 0, 5,
                           rvpkg_crc32(0, (const u8 *)"hello", 5));
    u32 data_off = 256 + tlen;

    w32(buf + 8, 1);              /* format */
    w32(buf + 12, 0);             /* flags */
    w32(buf + 16, 2);             /* count */
    w32(buf + 20, 256);           /* table_off */
    w32(buf + 24, tlen);          /* table_len */
    w32(buf + 28, data_off);      /* data_off */
    w32(buf + 32, 5);             /* data_len */
    w32(buf + 36, 5);             /* total_bytes */
    memcpy(buf + 40, "Test pack", 10);
    memcpy(buf + 104, "1.0", 4);
    memcpy(buf + 136, "host test", 10);
    w32(buf + 200, 0);
    w32(buf + 200, rvpkg_crc32(0, buf, 256));
    memcpy(buf + data_off, "hello", 5);
    return data_off + 5;
}

int main(void)
{
    u8 pkg[1024];
    RvpkgInfo info;
    u32 tlen;

    printf("crc32(hello) = %08x\n", rvpkg_crc32(0, (const u8 *)"hello", 5));
    check("crc32 known vector", rvpkg_crc32(0, (const u8 *)"hello", 5) ==
                                0x3610A686u);

    make_pkg(pkg);
    check("valid header", rvpkg_header_parse(pkg, 256, &info) == RVPKG_OK);
    check("header name", strcmp(info.name, "Test pack") == 0);
    check("header version", strcmp(info.version, "1.0") == 0);
    check("header count", info.count == 2);
    tlen = info.table_len;
    check("valid table", rvpkg_table_check(pkg + 256, tlen, &info) ==
                         RVPKG_OK);

    make_pkg(pkg);
    pkg[1] = 'X';
    check("bad magic rejected", rvpkg_header_parse(pkg, 256, &info) ==
                                RVPKG_EFMT);

    make_pkg(pkg);
    pkg[40] ^= 0x20;
    check("header crc rejected", rvpkg_header_parse(pkg, 256, &info) ==
                                 RVPKG_EFMT);

    make_pkg(pkg);
    w32(pkg + 8, 2);
    check("newer format rejected", rvpkg_header_parse(pkg, 256, &info) ==
                                  RVPKG_EVER);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    pkg[256 + 16] = '/';          /* "/ystem" */
    check("absolute path rejected",
          rvpkg_table_check(pkg + 256, tlen, &info) == RVPKG_EPATH);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    memcpy(pkg + 256 + 16, "../x..", 6);
    check("dot-dot path rejected",
          rvpkg_table_check(pkg + 256, tlen, &info) == RVPKG_EPATH);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    pkg[256] = 7;                 /* path_len 7, eats the padding byte */
    check("bad path length rejected",
          rvpkg_table_check(pkg + 256, tlen, &info) == RVPKG_EPATH);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    w32(pkg + 256 + 24 + 4, 4);   /* second entry offset 4 with size 5 */
    check("data range rejected",
          rvpkg_table_check(pkg + 256, tlen, &info) == RVPKG_EFMT);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    w32(pkg + 256 + 24 + 8, 9);   /* size past data_len */
    check("oversized file rejected",
          rvpkg_table_check(pkg + 256, tlen, &info) == RVPKG_EFMT);

    make_pkg(pkg);
    rvpkg_header_parse(pkg, 256, &info);
    check("trailing table byte rejected",
          rvpkg_table_check(pkg + 256, tlen + 1, &info) == RVPKG_EFMT);

    printf("%s (%d failures)\n", failures ? "FAILED" : "all tests passed",
           failures);
    return failures ? 1 : 0;
}

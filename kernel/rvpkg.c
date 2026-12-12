/* .rvpkg sideloading packages: parse, verify, extract.  See rvpkg.h for the
   on-disk format.  Parsing and the checksum walk are pure; only the extract
   step touches the mounted RVFS volume. */

#include "rvpkg.h"
#include "rvfs.h"
#include "string.h"

#define RVPKG_CRC_POLY 0xEDB88320u

static u32 crc_tab[256];
static int crc_ready;

static void crc_build(void)
{
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (RVPKG_CRC_POLY ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
    crc_ready = 1;
}

/* zlib-style crc32: pass the previous result to continue a checksum. */
u32 rvpkg_crc32(u32 crc, const u8 *data, u32 len)
{
    if (!crc_ready)
        crc_build();
    crc = ~crc;
    for (u32 i = 0; i < len; i++)
        crc = crc_tab[(crc ^ data[i]) & 255u] ^ (crc >> 8);
    return ~crc;
}

static u32 rd16(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8);
}

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static int str_field(const u8 *p, u32 n, char *out)
{
    u32 i = 0;
    while (i < n && p[i])
        i++;
    if (i == n)
        return 0;               /* no terminator: a damaged header */
    for (u32 k = 0; k <= i; k++)
        out[k] = (char)p[k];
    return 1;
}

static int path_ok(const u8 *p, u32 n)
{
    if (n == 0 || n > RVPKG_PATH_MAX)
        return 0;
    if (p[0] == '/' || p[n - 1] == '/')
        return 0;

    u32 comp = 0, start = 0;
    for (u32 i = 0; i <= n; i++) {
        if (i == n || p[i] == '/') {
            if (comp == 0 || comp > RVFS_NAME_MAX)
                return 0;
            if (comp == 1 && p[start] == '.')
                return 0;
            if (comp == 2 && p[start] == '.' && p[start + 1] == '.')
                return 0;
            comp = 0;
            start = i + 1;
        } else {
            u8 c = p[i];
            if (c == '\\' || c < 0x20 || c == 0x7f)
                return 0;
            comp++;
        }
    }
    return 1;
}

int rvpkg_header_parse(const u8 *hdr, u32 len, RvpkgInfo *out)
{
    static const u8 magic[8] = { 'R', 'V', 'O', 'S', 'P', 'K', 'G', 0 };

    if (!hdr || !out || len < RVPKG_HDR_BYTES)
        return RVPKG_EFMT;
    for (u32 i = 0; i < 8; i++)
        if (hdr[i] != magic[i])
            return RVPKG_EFMT;

    u32 format = rd32(hdr + 8);
    if (format != RVPKG_FORMAT)
        return RVPKG_EVER;
    if (rd32(hdr + 12) != 0)
        return RVPKG_EFMT;

    u32 count = rd32(hdr + 16);
    u32 table_off = rd32(hdr + 20);
    u32 table_len = rd32(hdr + 24);
    u32 data_off = rd32(hdr + 28);
    u32 data_len = rd32(hdr + 32);
    u32 total = rd32(hdr + 36);

    if (count == 0 || count > RVPKG_MAX_FILES)
        return RVPKG_EFMT;
    if (table_off != RVPKG_HDR_BYTES)
        return RVPKG_EFMT;
    if (table_len == 0 || table_len > RVPKG_TABLE_MAX)
        return RVPKG_EFMT;
    if (data_off < table_off || table_len > data_off - table_off)
        return RVPKG_EFMT;
    if (data_off & 3u)
        return RVPKG_EFMT;
    if (total != data_len)
        return RVPKG_EFMT;

    u8 tmp[RVPKG_HDR_BYTES];
    memcpy(tmp, hdr, sizeof(tmp));
    tmp[200] = tmp[201] = tmp[202] = tmp[203] = 0;
    if (rvpkg_crc32(0, tmp, sizeof(tmp)) != rd32(hdr + 200))
        return RVPKG_EFMT;

    if (!str_field(hdr + 40, 64, out->name))
        return RVPKG_EFMT;
    if (!str_field(hdr + 104, 32, out->version))
        return RVPKG_EFMT;
    if (!str_field(hdr + 136, 64, out->author))
        return RVPKG_EFMT;

    out->format = format;
    out->count = count;
    out->table_off = table_off;
    out->table_len = table_len;
    out->data_off = data_off;
    out->data_len = data_len;
    out->total_bytes = total;
    return RVPKG_OK;
}

int rvpkg_table_check(const u8 *table, u32 len, const RvpkgInfo *info)
{
    if (!table || !info)
        return RVPKG_EFMT;
    if (info->count == 0 || info->count > RVPKG_MAX_FILES)
        return RVPKG_EFMT;

    u32 pos = 0, prev_end = 0, sum = 0;
    for (u32 i = 0; i < info->count; i++) {
        if (pos > len || len - pos < RVPKG_ENTRY_BYTES)
            return RVPKG_EFMT;

        u32 path_len = rd16(table + pos);
        u8 type = table[pos + 2];
        u32 off = rd32(table + pos + 4);
        u32 size = rd32(table + pos + 8);
        u32 crc = rd32(table + pos + 12);

        if (path_len == 0 || path_len > RVPKG_PATH_MAX)
            return RVPKG_EPATH;
        u32 need = RVPKG_ENTRY_BYTES + ((path_len + 3u) & ~3u);
        if (need > len - pos)
            return RVPKG_EFMT;
        if (!path_ok(table + pos + RVPKG_ENTRY_BYTES, path_len))
            return RVPKG_EPATH;

        if (type > 1)
            return RVPKG_EFMT;
        if (type == 1) {
            if (size != 0 || crc != 0)
                return RVPKG_EFMT;
        } else {
            if (off < prev_end || off > info->data_len)
                return RVPKG_EFMT;
            if (sum > info->data_len || size > info->data_len - sum)
                return RVPKG_EFMT;
            if (size > info->data_len - off)
                return RVPKG_EFMT;
            prev_end = off + size;
            sum += size;
        }
        pos += need;
    }
    if (pos != len)
        return RVPKG_EFMT;
    if (sum != info->data_len || info->total_bytes != sum)
        return RVPKG_EFMT;
    return RVPKG_OK;
}

const char *rvpkg_strerror(int rc)
{
    switch (rc) {
    case RVPKG_OK:     return "ok";
    case RVPKG_EFMT:   return "not a valid package";
    case RVPKG_EVER:   return "newer package format";
    case RVPKG_EPATH:  return "unsafe path in package";
    case RVPKG_ECRC:   return "package checksum mismatch";
    case RVPKG_EIO:    return "volume not ready";
    case RVPKG_ENOSPC: return "not enough space";
    case RVPKG_EFS:    return "filesystem refused a write";
    default:           return "package error";
    }
}

#ifndef RVPKG_NO_INSTALL

static u8 pkg_table[RVPKG_TABLE_MAX];
static u8 pkg_io[RVPKG_CHUNK];

static int pkg_read(const char *path, u32 off, void *buf, u32 len)
{
    int r = rvfs_read(path, off, buf, len);
    return r == (int)len ? RVPKG_OK : RVPKG_EIO;
}

int rvpkg_info(const char *path, RvpkgInfo *out)
{
    if (!rvfs_mounted())
        return RVPKG_EIO;

    RvfsStat st;
    if (rvfs_stat(path, &st) != RVFS_OK || st.type != 1)
        return RVPKG_EFMT;
    if (st.size < RVPKG_HDR_BYTES)
        return RVPKG_EFMT;

    u8 hdr[RVPKG_HDR_BYTES];
    int rc = pkg_read(path, 0, hdr, sizeof(hdr));
    if (rc)
        return rc;

    RvpkgInfo info;
    rc = rvpkg_header_parse(hdr, sizeof(hdr), &info);
    if (rc)
        return rc;
    if (info.data_off > st.size || info.data_len > st.size - info.data_off)
        return RVPKG_EFMT;
    if (info.table_len > sizeof(pkg_table))
        return RVPKG_EFMT;

    rc = pkg_read(path, info.table_off, pkg_table, info.table_len);
    if (rc)
        return rc;
    rc = rvpkg_table_check(pkg_table, info.table_len, &info);
    if (rc)
        return rc;

    if (out)
        *out = info;
    return RVPKG_OK;
}

typedef struct {
    u32 path_len;
    u8 type;
    u32 offset;
    u32 size;
    u32 crc;
    const char *path;
} PkgEntry;

static int entry_at(u32 index, PkgEntry *e)
{
    u32 pos = 0;
    for (u32 i = 0; i <= index; i++) {
        u32 path_len = rd16(pkg_table + pos);
        u32 need = RVPKG_ENTRY_BYTES + ((path_len + 3u) & ~3u);
        if (i == index) {
            e->path_len = path_len;
            e->type = pkg_table[pos + 2];
            e->offset = rd32(pkg_table + pos + 4);
            e->size = rd32(pkg_table + pos + 8);
            e->crc = rd32(pkg_table + pos + 12);
            e->path = (const char *)(pkg_table + pos + RVPKG_ENTRY_BYTES);
            return 1;
        }
        pos += need;
    }
    return 0;
}

static int verify_data(const char *path, const RvpkgInfo *info)
{
    PkgEntry e;
    for (u32 i = 0; i < info->count; i++) {
        if (!entry_at(i, &e))
            return RVPKG_EFMT;
        if (e.type != 0)
            continue;

        u32 crc = 0, done = 0;
        while (done < e.size) {
            u32 chunk = e.size - done;
            if (chunk > RVPKG_CHUNK)
                chunk = RVPKG_CHUNK;
            int rc = pkg_read(path, info->data_off + e.offset + done,
                              pkg_io, chunk);
            if (rc)
                return rc;
            crc = rvpkg_crc32(crc, pkg_io, chunk);
            done += chunk;
        }
        if (crc != e.crc)
            return RVPKG_ECRC;
    }
    return RVPKG_OK;
}

static int map_fs(int r)
{
    if (r == RVFS_ENOSPC || r == RVFS_EFBIG)
        return RVPKG_ENOSPC;
    return RVPKG_EFS;
}

static int ensure_parents(char *dest)
{
    for (char *p = dest + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = 0;
        int r = rvfs_mkdir(dest);
        int bad = 0;
        if (r < 0) {
            if (r != RVFS_EEXIST) {
                bad = map_fs(r);
            } else {
                /* dest still ends at this slash: check the parent itself,
                   not the full destination. */
                RvfsStat st;
                if (rvfs_stat(dest, &st) != RVFS_OK || st.type != 2)
                    bad = RVPKG_EFS;
            }
        }
        *p = '/';
        if (bad)
            return bad;
    }
    return RVPKG_OK;
}

static int write_one(const char *pkg, const RvpkgInfo *info,
                     const char *dest, const PkgEntry *e)
{
    int r = rvfs_create(dest);
    if (r < 0)
        return map_fs(r);

    u32 done = 0;
    while (done < e->size) {
        u32 chunk = e->size - done;
        if (chunk > RVPKG_CHUNK)
            chunk = RVPKG_CHUNK;
        int rc = pkg_read(pkg, info->data_off + e->offset + done,
                          pkg_io, chunk);
        if (rc)
            return rc;
        r = rvfs_write(dest, done, pkg_io, chunk);
        if (r != (int)chunk)
            return map_fs(r < 0 ? r : RVFS_EIO);
        done += chunk;
    }
    return RVPKG_OK;
}

int rvpkg_install(const char *path, RvpkgResult *out)
{
    RvpkgInfo info;
    int rc = rvpkg_info(path, &info);
    if (rc)
        return rc;

    /* Check every byte before the first write, so a damaged package cannot
       leave half of itself on the volume. */
    rc = verify_data(path, &info);
    if (rc)
        return rc;

    u32 files = 0, dirs = 0, bytes = 0;
    PkgEntry e;
    for (u32 i = 0; i < info.count; i++) {
        if (!entry_at(i, &e))
            return RVPKG_EFMT;

        char dest[RVPKG_PATH_MAX + 2];
        dest[0] = '/';
        for (u32 k = 0; k < e.path_len; k++)
            dest[k + 1] = e.path[k];
        dest[e.path_len + 1] = 0;

        /* A package must not overwrite the file it is being read from. */
        if (strcmp(dest, path) == 0)
            return RVPKG_EFS;

        rc = ensure_parents(dest);
        if (rc)
            return rc;

        if (e.type == 1) {
            int r = rvfs_mkdir(dest);
            if (r < 0 && r != RVFS_EEXIST)
                return map_fs(r);
            dirs++;
        } else {
            rc = write_one(path, &info, dest, &e);
            if (rc)
                return rc;
            files++;
            bytes += e.size;
        }
    }

    rvfs_sync();
    if (out) {
        out->files = files;
        out->dirs = dirs;
        out->bytes = bytes;
        for (u32 i = 0; i < sizeof(out->name) - 1; i++) {
            out->name[i] = info.name[i];
            if (!info.name[i])
                break;
        }
    }
    return RVPKG_OK;
}

#endif /* RVPKG_NO_INSTALL */

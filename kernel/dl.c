/* Downloads.

   The browser keeps the bytes of the page it fetched, so saving is one write
   to the RVFS volume: no second request and no second copy of the body. */

#include "dl.h"
#include "net.h"
#include "rvfs.h"
#include "string.h"

static char dl_status[96];

static char lower_c(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int strstr_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0])
        return 0;
    for (int i = 0; hay[i]; i++) {
        int k = 0;
        while (needle[k] && lower_c(hay[i + k]) == lower_c(needle[k]))
            k++;
        if (!needle[k])
            return 1;
    }
    return 0;
}

static int is_alnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9');
}

void dl_name_from_url(const char *url, char *out, int max)
{
    int n = (int)strlen(url);
    int end = n;
    for (int i = 0; i < n; i++) {
        if (url[i] == '?' || url[i] == '#') {
            end = i;
            break;
        }
    }
    int slash = -1;
    for (int i = 0; i < end; i++)
        if (url[i] == '/')
            slash = i;
    int start = slash + 1;
    if (start >= end) {
        int k = 0;
        const char *d = "download";
        while (d[k] && k < max - 1) { out[k] = d[k]; k++; }
        out[k] = 0;
        return;
    }
    int k = 0;
    for (int i = start; i < end && k < max - 1; i++) {
        char c = url[i];
        if (c == '%' && i + 2 < end) {
            int hi = url[i + 1], lo = url[i + 2];
            int v = -1;
            if (hi >= '0' && hi <= '9') v = hi - '0';
            else if (hi >= 'a' && hi <= 'f') v = hi - 'a' + 10;
            else if (hi >= 'A' && hi <= 'F') v = hi - 'A' + 10;
            if (v >= 0) {
                int v2 = -1;
                if (lo >= '0' && lo <= '9') v2 = lo - '0';
                else if (lo >= 'a' && lo <= 'f') v2 = lo - 'a' + 10;
                else if (lo >= 'A' && lo <= 'F') v2 = lo - 'A' + 10;
                if (v2 >= 0) {
                    int ch = v * 16 + v2;
                    if (is_alnum((char)ch) || ch == '.' || ch == '-' ||
                        ch == '_')
                        out[k++] = (char)ch;
                    i += 2;
                    continue;
                }
            }
        }
        if (is_alnum(c) || c == '.' || c == '-' || c == '_')
            out[k++] = c;
        else if (c == ' ')
            out[k++] = '_';
    }
    out[k] = 0;
    if (!k) {
        const char *d = "download";
        int j = 0;
        while (d[j] && j < max - 1) { out[j] = d[j]; j++; }
        out[j] = 0;
    }
}

int dl_ensure_dir(void)
{
    if (!rvfs_mounted())
        return RVFS_EIO;
    RvfsStat st;
    if (rvfs_stat(DL_DIR, &st) == RVFS_OK)
        return RVFS_OK;
    /* rvfs_mkdir returns the new inode number, which is not RVFS_OK. */
    return rvfs_mkdir(DL_DIR) < 0 ? RVFS_EIO : RVFS_OK;
}

static int path_exists(const char *path)
{
    RvfsStat st;
    return rvfs_stat(path, &st) == RVFS_OK;
}

static void build_path(char *out, int max, const char *dir, const char *name)
{
    int n = 0;
    while (dir[n] && n < max - 1) { out[n] = dir[n]; n++; }
    if (n > 0 && out[n - 1] != '/' && n < max - 1)
        out[n++] = '/';
    int k = 0;
    while (name[k] && n < max - 1)
        out[n++] = name[k++];
    out[n] = 0;
}

static void put_u32(char *dst, u32 v)
{
    char tmp[12];
    int k = 0;
    if (!v) tmp[k++] = '0';
    while (v) { tmp[k++] = (char)('0' + v % 10u); v /= 10u; }
    int o = 0;
    while (k--) dst[o++] = tmp[k];
    dst[o] = 0;
}

static int dl_store(const u8 *data, int n, const char *url, char *name_out,
                    int name_len);

int dl_save(const u8 *data, int n, const char *url, char *name_out,
            int name_len)
{
    if (!rvfs_mounted()) {
        const char *m = "No disk to save to";
        int k = 0;
        while (m[k]) { dl_status[k] = m[k]; k++; }
        dl_status[k] = 0;
        return -1;
    }
    if (dl_ensure_dir() != RVFS_OK)
        return -1;
    return dl_store(data, n, url, name_out, name_len);
}

static int dl_store(const u8 *data, int n, const char *url, char *name_out,
                    int name_len)
{
    char name[DL_NAME_MAX + 1];
    dl_name_from_url(url, name, sizeof(name));

    /* Give the file an extension that matches what the server said. */
    const char *ct = net_http_content_type();
    int has_dot = 0;
    for (int i = 0; name[i]; i++)
        if (name[i] == '.')
            has_dot = 1;
    if (!has_dot) {
        const char *ext = 0;
        if (strstr_ci(ct, "png")) ext = ".png";
        else if (strstr_ci(ct, "jpeg")) ext = ".jpg";
        else if (strstr_ci(ct, "gif")) ext = ".gif";
        else if (strstr_ci(ct, "pdf")) ext = ".pdf";
        else if (strstr_ci(ct, "zip")) ext = ".zip";
        else if (strstr_ci(ct, "html")) ext = ".html";
        else if (strstr_ci(ct, "text/plain")) ext = ".txt";
        else ext = ".bin";
        int k = (int)strlen(name);
        for (int i = 0; ext[i] && k < DL_NAME_MAX; i++)
            name[k++] = ext[i];
        name[k] = 0;
    }

    /* Never overwrite: suffix a counter instead. */
    char path[128];
    build_path(path, sizeof(path), DL_DIR, name);
    if (path_exists(path)) {
        char base[DL_NAME_MAX + 1];
        char ext[12];
        int k = 0, dot = -1;
        for (int i = 0; name[i]; i++) {
            if (name[i] == '.')
                dot = i;
        }
        int bl = dot > 0 ? dot : (int)strlen(name);
        if (bl > DL_NAME_MAX - 8)
            bl = DL_NAME_MAX - 8;
        for (int i = 0; i < bl; i++)
            base[k++] = name[i];
        base[k] = 0;
        int e = 0;
        if (dot > 0) {
            for (int i = dot; name[i] && e < 11; i++)
                ext[e++] = name[i];
        }
        ext[e] = 0;
        for (int n2 = 1; n2 < 100; n2++) {
            char num[8];
            put_u32(num, (u32)n2);
            k = 0;
            char tmp[DL_NAME_MAX + 1];
            for (int i = 0; base[i] && k < DL_NAME_MAX - 8; i++)
                tmp[k++] = base[i];
            tmp[k++] = '-';
            for (int i = 0; num[i] && k < DL_NAME_MAX - 8; i++)
                tmp[k++] = num[i];
            for (int i = 0; ext[i] && k < DL_NAME_MAX; i++)
                tmp[k++] = ext[i];
            tmp[k] = 0;
            build_path(path, sizeof(path), DL_DIR, tmp);
            if (!path_exists(path)) {
                int c = 0;
                while (tmp[c] && c < DL_NAME_MAX) { name[c] = tmp[c]; c++; }
                name[c] = 0;
                break;
            }
        }
    }

    int r = rvfs_create(path);
    if (r < 0) {
        const char *m = "Cannot create the file";
        int k = 0;
        while (m[k]) { dl_status[k] = m[k]; k++; }
        dl_status[k] = 0;
        return -1;
    }
    int w = rvfs_write(path, 0, data, (u32)n);
    if (w < 0) {
        const char *m = "Write failed (disk full?)";
        int k = 0;
        while (m[k]) { dl_status[k] = m[k]; k++; }
        dl_status[k] = 0;
        rvfs_unlink(path);
        return -1;
    }
    rvfs_sync();

    if (name_out && name_len > 0) {
        int k = 0;
        while (name[k] && k < name_len - 1) { name_out[k] = name[k]; k++; }
        name_out[k] = 0;
    }

    int k = 0;
    for (int i = 0; name[i] && k < 55; i++)
        dl_status[k++] = name[i];
    dl_status[k++] = ' ';
    dl_status[k++] = '(';
    char num[12];
    put_u32(num, (u32)n / 1024u);
    for (int i = 0; num[i] && k < 80; i++)
        dl_status[k++] = num[i];
    const char *kb = " KB)";
    for (int i = 0; kb[i] && k < 90; i++)
        dl_status[k++] = kb[i];
    dl_status[k] = 0;
    return n;
}

const char *dl_last(void)
{
    return dl_status;
}

int dl_list(DlEntry *out, int max)
{
    if (!rvfs_mounted() || max <= 0)
        return 0;
    if (rvfs_stat(DL_DIR, &(RvfsStat){0}) != RVFS_OK)
        return 0;
    int n = 0;
    for (int i = 0; i < 256 && n < max; i++) {
        RvfsEntry e;
        if (rvfs_readdir(DL_DIR, (u32)i, &e) <= 0)
            break;
        if (e.name[0] == '.')
            continue;
        if (e.type != 1)
            continue;
        int k = 0;
        while (e.name[k] && k < DL_NAME_MAX) {
            out[n].name[k] = e.name[k];
            k++;
        }
        out[n].name[k] = 0;
        out[n].size = e.size;
        n++;
    }
    /* Insertion sort by name: a downloads list is small. */
    for (int i = 1; i < n; i++) {
        DlEntry key = out[i];
        int j = i - 1;
        while (j >= 0 && strcmp(out[j].name, key.name) > 0) {
            out[j + 1] = out[j];
            j--;
        }
        out[j + 1] = key;
    }
    return n;
}

int dl_delete(const char *name)
{
    char path[128];
    build_path(path, sizeof(path), DL_DIR, name);
    return rvfs_unlink(path);
}

int dl_copy_to(const char *name, const char *dir)
{
    char src[128], dst[128];
    build_path(src, sizeof(src), DL_DIR, name);
    build_path(dst, sizeof(dst), dir, name);
    if (path_exists(dst))
        return -2;

    RvfsStat st;
    if (rvfs_stat(src, &st) != RVFS_OK)
        return -1;
    int r = rvfs_create(dst);
    if (r < 0)
        return r;

    /* Copy in blocks: a download can be much larger than any buffer the
       kernel could afford to keep around. */
    static u8 chunk[4096];
    u32 off = 0;
    while (off < st.size) {
        u32 want = st.size - off;
        if (want > sizeof(chunk))
            want = sizeof(chunk);
        int n = rvfs_read(src, off, chunk, want);
        if (n <= 0) {
            rvfs_unlink(dst);
            return n < 0 ? n : -1;
        }
        int w = rvfs_write(dst, off, chunk, (u32)n);
        if (w < 0) {
            rvfs_unlink(dst);
            return w;
        }
        off += (u32)n;
    }
    rvfs_sync();
    return (int)st.size;
}

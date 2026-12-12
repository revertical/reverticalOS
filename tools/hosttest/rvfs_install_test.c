/* Host test for installing a package into a mounted RVFS volume.
 *
 * kernel/rvfs.c runs against a RAM-backed DiskPart, so the test formats a
 * volume, copies the package onto it, installs it and reads the files back.
 * This is the path that failed when a package's parent directory already
 * existed: ensure_parents() stat'ed the full destination instead of the
 * parent and refused every install.
 */

#include "types.h"
#include "blk.h"
#include "disk.h"
#include "rvfs.h"
#include "rvpkg.h"

#include <stdio.h>
#include <string.h>

#define DISK_BYTES (1024u * 1024u)

static u8 disk[DISK_BYTES];
static int failures;

static void check(const char *name, int ok)
{
    printf("%-32s %s\n", name, ok ? "ok" : "FAIL");
    if (!ok)
        failures++;
}

int disk_read_part(const DiskPart *p, u32 off, u32 count, void *buf)
{
    u32 start = p->start_lba + off;
    if (!p || (start + count) * 512u > DISK_BYTES)
        return -1;
    memcpy(buf, disk + start * 512u, (size_t)count * 512u);
    return 0;
}

int disk_write_part(const DiskPart *p, u32 off, u32 count, const void *buf)
{
    u32 start = p->start_lba + off;
    if (!p || (start + count) * 512u > DISK_BYTES)
        return -1;
    memcpy(disk + start * 512u, buf, (size_t)count * 512u);
    return 0;
}

int blk_flush(int dev)
{
    (void)dev;
    return 0;
}

static int read_file(const char *path, char *out, int max)
{
    int n = rvfs_read(path, 0, out, (u32)max - 1);
    if (n < 0)
        return n;
    out[n] = 0;
    return n;
}

static int content_is(const char *path, const char *want)
{
    char buf[64];
    int n = read_file(path, buf, sizeof(buf));
    return n == (int)strlen(want) && strcmp(buf, want) == 0;
}

static int type_is(const char *path, int type)
{
    RvfsStat st;
    return rvfs_stat(path, &st) == RVFS_OK && st.type == type;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: %s package.rvpkg\n", argv[0]);
        return 2;
    }

    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        printf("cannot open %s\n", argv[1]);
        return 2;
    }
    u8 pkg[8192];
    size_t pkg_len = fread(pkg, 1, sizeof(pkg), f);
    fclose(f);
    check("package fits in the buffer", pkg_len > 0 && pkg_len < sizeof(pkg));

    DiskPart part;
    memset(&part, 0, sizeof(part));
    part.dev = 0;
    part.slot = -1;
    part.start_lba = 0;
    part.sectors = DISK_BYTES / 512u;
    part.type = 0x52;

    check("format", rvfs_format(&part, "Host test") == RVFS_OK);
    check("mount", rvfs_mount(&part) == RVFS_OK);

    check("create /Testsuite", rvfs_mkdir("/Testsuite") >= 0);
    int r = rvfs_create("/Testsuite/demo.rvpkg");
    check("create the package file", r >= 0);
    check("write the package",
          rvfs_write("/Testsuite/demo.rvpkg", 0, pkg, (u32)pkg_len) ==
          (int)pkg_len);

    RvpkgInfo info;
    check("parse the package", rvpkg_info("/Testsuite/demo.rvpkg", &info) ==
          RVPKG_OK);
    check("package name", strcmp(info.name, "Host install") == 0);
    check("package entries", info.count == 6);

    RvpkgResult res;
    int rc = rvpkg_install("/Testsuite/demo.rvpkg", &res);
    printf("install rc=%d (%s) files=%u dirs=%u bytes=%u\n", rc,
           rvpkg_strerror(rc), res.files, res.dirs, res.bytes);
    check("install succeeds", rc == RVPKG_OK);
    check("file count", res.files == 2);
    check("dir count", res.dirs == 4);
    check("byte count", res.bytes == 19);

    check("hello.txt content", content_is("/System/Apps/hello.txt", "hello"));
    check("note.txt content",
          content_is("/System/Docs/note.txt", "sideload note\n"));
    check("Sub is a directory", type_is("/System/Docs/Sub", 2));

    /* A second install replaces the files instead of failing on EEXIST. */
    rc = rvpkg_install("/Testsuite/demo.rvpkg", &res);
    check("reinstall succeeds", rc == RVPKG_OK);
    check("reinstall keeps content",
          content_is("/System/Docs/note.txt", "sideload note\n"));
    check("reinstall keeps the dir", type_is("/System/Docs/Sub", 2));

    check("sync", rvfs_sync() == RVFS_OK);

    printf("%s (%d failures)\n", failures ? "FAILED" : "all tests passed",
           failures);
    return failures ? 1 : 0;
}

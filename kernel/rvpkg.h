#ifndef RVOS_RVPKG_H
#define RVOS_RVPKG_H

#include "types.h"

/* .rvpkg: a sideloading package for ReverticalOS.

   A package is one flat file holding a 256-byte header, a table of entries
   and then the file data the entries point at.  Every path in the table is
   relative to the volume root and uses '/' separators, so a package that
   contains

       System/Apps/hello.rvx
       System/Libs/hello.lib

   installs those two files at /System/Apps/hello.rvx and
   /System/Libs/hello.lib.  Directories are created as needed; an entry of
   type 1 creates a directory explicitly, which is how an empty directory
   survives packing.

   Header (little endian, 256 bytes):

        0   u8  magic[8]       "RVOSPKG" and a NUL
        8   u32 format         1
       12   u32 flags          0
       16   u32 count          entries in the table
       20   u32 table_off      256
       24   u32 table_len      bytes of table
       28   u32 data_off       offset of the first file's bytes
       32   u32 data_len       bytes of file data
       36   u32 total_bytes    sum of the file sizes (equals data_len)
       40   char name[64]
      104   char version[32]
      136   char author[64]
      200   u32 crc32          header crc, computed with this field zero
      204   reserved          to 256

   Table entry:

        0   u16 path_len
        2   u8  type           0 = file, 1 = directory
        3   u8  reserved
        4   u32 offset         from data_off
        8   u32 size
       12   u32 crc32          data crc, zero for a directory
       16   char path[path_len], padded to a 4-byte boundary

   Paths may not be absolute, may not contain "." or ".." components, and
   each component is limited to RVFS_NAME_MAX.  The installer checks every
   path and every crc before it writes anything, so a truncated or edited
   package is refused rather than half-installed. */

#define RVPKG_HDR_BYTES    256u
#define RVPKG_ENTRY_BYTES  16u
#define RVPKG_PATH_MAX     160u
#define RVPKG_MAX_FILES    1024u
#define RVPKG_TABLE_MAX    (192u * 1024u)
#define RVPKG_CHUNK        4096u

#define RVPKG_FORMAT       1u

/* Error codes, all negative. */
#define RVPKG_OK        0
#define RVPKG_EFMT     -1   /* not a package, or a damaged header/table */
#define RVPKG_EVER     -2   /* unsupported format version */
#define RVPKG_EPATH    -3   /* an entry path is not safe or not valid */
#define RVPKG_ECRC     -4   /* file data does not match its checksum */
#define RVPKG_EIO      -5   /* the package file could not be read */
#define RVPKG_ENOSPC   -6   /* the volume is full */
#define RVPKG_EFS      -7   /* the filesystem refused an operation */

typedef struct {
    u32 format;
    u32 count;
    u32 table_off;
    u32 table_len;
    u32 data_off;
    u32 data_len;
    u32 total_bytes;
    char name[65];
    char version[33];
    char author[65];
} RvpkgInfo;

typedef struct {
    u32 files;
    u32 dirs;
    u32 bytes;
    char name[65];
} RvpkgResult;

/* Read and validate a package's header and table without touching any file
   outside the package. */
int rvpkg_info(const char *path, RvpkgInfo *out);

/* Verify every entry and then extract the package into the mounted volume.
   Nothing is written until all checksums have passed. */
int rvpkg_install(const char *path, RvpkgResult *out);

const char *rvpkg_strerror(int rc);

/* The pieces above, exposed so the host test can exercise the parser
   without a mounted volume. */
int rvpkg_header_parse(const u8 *hdr, u32 len, RvpkgInfo *out);
int rvpkg_table_check(const u8 *table, u32 len, const RvpkgInfo *info);
u32 rvpkg_crc32(u32 crc, const u8 *data, u32 len);

#endif

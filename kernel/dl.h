#ifndef RVOS_DL_H
#define RVOS_DL_H

#include "types.h"

/* Downloads: fetch a URL and keep the bytes on the RVFS volume under
   /Downloads, plus the small amount of file management the Downloads window
   needs. */

#define DL_DIR        "/Downloads"
#define DL_NAME_MAX   63

typedef struct {
    char name[DL_NAME_MAX + 1];
    u32 size;
} DlEntry;

/* Create /Downloads if it does not exist. */
int  dl_ensure_dir(void);

/* Files in /Downloads, sorted by name.  Returns the count. */
int  dl_list(DlEntry *out, int max);

/* Save an already-fetched body (the browser already has the bytes). */
int  dl_save(const u8 *data, int len, const char *url, char *name_out,
             int name_len);

/* A short human sentence about the last download, for the status bar. */
const char *dl_last(void);

int  dl_delete(const char *name);

/* Copy one downloaded file into another directory. */
int  dl_copy_to(const char *name, const char *dir);

/* Pick a file name for a URL, without the query string. */
void dl_name_from_url(const char *url, char *out, int max);

#endif

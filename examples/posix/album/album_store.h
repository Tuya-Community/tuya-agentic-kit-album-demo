/**
 * @file album_store.h
 * @brief PC photo album store: a directory of files plus an index.json of
 *        cloud records, with capacity eviction and atomic writes.
 *
 * Demo-side code (libc stdio is fine here; module PAL rules don't apply).
 * Implements the album_dl_config storage callbacks; all mutating entry
 * points run on the album worker thread, list/exists may be called from
 * anywhere (guarded by a PAL mutex).
 */
#ifndef ALBUM_STORE_H
#define ALBUM_STORE_H

#include "album_client.h"
#include "pal.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char     dir[256];      /* album root; created if missing */
    uint32_t max_files;     /* product cap: 300 */
    const pal_t *pal;       /* for the store mutex (e.g. tai_pal_posix()) */
    /* Called (worker thread) after an eviction so the app can report the
     * delete to the cloud; may be NULL. */
    void (*on_evict)(void *ud, const char *realFn);
    void *ud;
} album_store_cfg_t;

int  album_store_init(const album_store_cfg_t *cfg);
void album_store_deinit(void);

/* album_dl_config storage boundary */
int  album_store_save(void *ud, const char *realFn, const uint8_t *data,
                      size_t len, const char *prefix, const char *meta,
                      const char *title);
int  album_store_delete(void *ud, const char *realFn);
int  album_store_exists(void *ud, const char *realFn);
int  album_store_get_record(void *ud, const char *realFn,
                            char *prefix, size_t prefix_cap,
                            char *meta, size_t meta_cap);
/* Copy the stored title ("" when none) for a photo. 0 = found. */
int  album_store_get_title(const char *realFn, char *out, size_t cap);

/* Name-sorted listing (photos only; capacity `max` entries), returns count.
 * Caller owns the array of ALBUM_ITEM_NAME_MAX+1 buffers. */
int  album_store_list(char names[][ALBUM_ITEM_NAME_MAX + 1], int max);

uint32_t album_store_count(void);

#endif

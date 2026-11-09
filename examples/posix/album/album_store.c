/**
 * @file album_store.c
 * @brief Directory-backed album store with an index.json of cloud records.
 *
 * Durability rules carried over from the reference product firmware:
 * - files land as <name>.tmp then rename onto the final name, so a crash
 *   mid-write never destroys the previous copy of a re-pushed photo;
 * - the index is rewritten the same way (tmp + rename);
 * - capacity eviction removes the oldest-recorded photo (by ts) AFTER the
 *   new save lands, and notifies the app so the delete reaches the cloud.
 */

#include "album_store.h"

#include "cJSON.h"
#include "pal.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

typedef struct {
    char prefix[ALBUM_DL_MAX_PREFIX_WIRE + 1];
    char meta[ALBUM_DL_MAX_META_WIRE + 1];
    char title[ALBUM_DL_MAX_TITLE + 1];
    long  ts;
} record_t;

#define MAX_RECORDS 512

/* The store's own index lives in the album dir; never treat it as a photo. */
#define ALBUM_STORE_INDEX_FILE "index.json"

static struct {
    album_store_cfg_t cfg;
    record_t  rec[MAX_RECORDS];
    char      names[MAX_RECORDS][ALBUM_ITEM_NAME_MAX + 1];
    int       count;
    void     *mutex;
    const pal_t *pal;
} s;

static void lock(void)   { if (s.mutex) s.pal->mutex_lock(s.mutex); }
static void unlock(void) { if (s.mutex) s.pal->mutex_unlock(s.mutex); }

static int find_locked(const char *realFn)
{
    for (int i = 0; i < s.count; ++i) {
        if (!strcmp(s.names[i], realFn)) return i;
    }
    return -1;
}

static int ensure_dir(const char *path)
{
    if (mkdir(path, 0755) == 0 || errno == EEXIST) return 0;
    return -1;
}

static void path_of(char *out, size_t cap, const char *name, const char *suffix)
{
    snprintf(out, cap, "%s/%s%s", s.cfg.dir, name, suffix ? suffix : "");
}

static int index_write_locked(void)
{
    char tmp[300];
    path_of(tmp, sizeof(tmp), ALBUM_STORE_INDEX_FILE, ".tmp");

    cJSON *root = cJSON_CreateObject();
    cJSON *records = cJSON_AddObjectToObject(root, "records");
    for (int i = 0; i < s.count; ++i) {
        cJSON *r = cJSON_AddObjectToObject(records, s.names[i]);
        cJSON_AddStringToObject(r, "prefix", s.rec[i].prefix);
        cJSON_AddStringToObject(r, "meta", s.rec[i].meta);
        cJSON_AddStringToObject(r, "title", s.rec[i].title);
        cJSON_AddNumberToObject(r, "ts", (double)s.rec[i].ts);
    }
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return -1;

    int ok = -1;
    FILE *f = fopen(tmp, "w");
    if (f) {
        ok = (fputs(text, f) != EOF && fflush(f) == 0) ? 0 : -1;
        fclose(f);
    }
    cJSON_free(text);
    if (ok == 0) {
        char final[300];
        path_of(final, sizeof(final), ALBUM_STORE_INDEX_FILE, NULL);
        if (rename(tmp, final) != 0) {
            remove(final);
            if (rename(tmp, final) != 0) ok = -1;
        }
    } else {
        remove(tmp);
    }
    return ok;
}

static void index_load(void)
{
    char path[300];
    path_of(path, sizeof(path), ALBUM_STORE_INDEX_FILE, NULL);
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[64 * 1024];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) return;
    const cJSON *records = cJSON_GetObjectItemCaseSensitive(root, "records");
    const cJSON *entry = NULL;
    cJSON_ArrayForEach(entry, records) {
        if (s.count >= MAX_RECORDS) break;
        const char *name = entry->string;
        if (!name || strlen(name) > ALBUM_ITEM_NAME_MAX) continue;
        if (!strcmp(name, ALBUM_STORE_INDEX_FILE)) continue;   /* stale dirty record */
        const cJSON *v;
        char file[300];
        path_of(file, sizeof(file), name, NULL);
        struct stat st;
        if (stat(file, &st) != 0) continue;   /* record without file: forget */
        snprintf(s.names[s.count], ALBUM_ITEM_NAME_MAX + 1, "%s", name);
        record_t *r = &s.rec[s.count];
        memset(r, 0, sizeof(*r));
        if ((v = cJSON_GetObjectItemCaseSensitive(entry, "prefix")) && cJSON_IsString(v))
            snprintf(r->prefix, sizeof(r->prefix), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItemCaseSensitive(entry, "meta")) && cJSON_IsString(v))
            snprintf(r->meta, sizeof(r->meta), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItemCaseSensitive(entry, "title")) && cJSON_IsString(v))
            snprintf(r->title, sizeof(r->title), "%s", v->valuestring);
        if ((v = cJSON_GetObjectItemCaseSensitive(entry, "ts")) && cJSON_IsNumber(v))
            r->ts = (long)v->valuedouble;
        else
            r->ts = (long)st.st_mtime;
        s.count++;
    }
    cJSON_Delete(root);
}

/* Adopt files present in the dir without a record (e.g. the index was lost):
 * the photo is real on disk, so it joins the album with an empty record. */
static void adopt_orphans_locked(void)
{
    DIR *d = opendir(s.cfg.dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *n = e->d_name;
        size_t len = strlen(n);
        if (len == 0 || len > ALBUM_ITEM_NAME_MAX || n[0] == '.') continue;
        if (len > 4 && !strcmp(n + len - 4, ".tmp")) continue;
        if (!strcmp(n, ALBUM_STORE_INDEX_FILE)) continue;
        if (find_locked(n) >= 0) continue;
        char file[300];
        path_of(file, sizeof(file), n, NULL);
        struct stat st;
        if (stat(file, &st) != 0 || S_ISDIR(st.st_mode)) continue;
        if (s.count >= MAX_RECORDS) break;
        snprintf(s.names[s.count], ALBUM_ITEM_NAME_MAX + 1, "%s", n);
        memset(&s.rec[s.count], 0, sizeof(record_t));
        s.rec[s.count].ts = (long)st.st_mtime;
        s.count++;
    }
    closedir(d);
}

int album_store_init(const album_store_cfg_t *cfg)
{
    if (!cfg || !cfg->dir[0] || cfg->max_files == 0 || cfg->max_files > MAX_RECORDS ||
        !cfg->pal || !cfg->pal->mutex_create || !cfg->pal->mutex_destroy) {
        return -1;
    }
    memset(&s, 0, sizeof(s));
    s.cfg = *cfg;
    s.pal = cfg->pal;
    if (ensure_dir(s.cfg.dir) != 0) return -1;
    s.mutex = s.pal->mutex_create();
    if (!s.mutex) return -1;
    index_load();
    adopt_orphans_locked();
    return 0;
}

void album_store_deinit(void)
{
    if (s.mutex) s.pal->mutex_destroy(s.mutex);
    memset(&s, 0, sizeof(s));
}

int album_store_save(void *ud, const char *realFn, const uint8_t *data,
                     size_t len, const char *prefix, const char *meta,
                     const char *title)
{
    (void)ud;
    if (!realFn || !realFn[0] || strlen(realFn) > ALBUM_ITEM_NAME_MAX ||
        !data || len == 0) {
        return -1;
    }

    char tmp[300], final[300];
    lock();
    path_of(tmp, sizeof(tmp), realFn, ".tmp");
    path_of(final, sizeof(final), realFn, NULL);

    FILE *f = fopen(tmp, "wb");
    if (!f) { unlock(); return -1; }
    size_t wrote = fwrite(data, 1, len, f);
    int flush_ok = (fflush(f) == 0);
    fclose(f);
    if (wrote != len || !flush_ok) {
        remove(tmp);
        unlock();
        return -1;
    }
    if (rename(tmp, final) != 0) {
        remove(final);
        if (rename(tmp, final) != 0) {
            remove(tmp);
            unlock();
            return -1;
        }
    }

    int idx = find_locked(realFn);
    if (idx < 0 && s.count < MAX_RECORDS) {
        idx = s.count++;
        snprintf(s.names[idx], ALBUM_ITEM_NAME_MAX + 1, "%s", realFn);
    }
    if (idx >= 0) {
        record_t *r = &s.rec[idx];
        memset(r, 0, sizeof(*r));
        snprintf(r->prefix, sizeof(r->prefix), "%s", prefix ? prefix : "");
        snprintf(r->meta, sizeof(r->meta), "%s", meta ? meta : "");
        snprintf(r->title, sizeof(r->title), "%s", title ? title : "");
        r->ts = (long)time(NULL);
    }
    index_write_locked();

    /* Capacity: evict the oldest after the new photo is safely on disk. */
    char evicted[ALBUM_ITEM_NAME_MAX + 1] = {0};
    while (s.count > (int)s.cfg.max_files) {
        int oldest = 0;
        for (int i = 1; i < s.count; ++i) {
            if (s.rec[i].ts < s.rec[oldest].ts) oldest = i;
        }
        char victim[300];
        path_of(victim, sizeof(victim), s.names[oldest], NULL);
        remove(victim);
        snprintf(evicted, sizeof(evicted), "%s", s.names[oldest]);
        memmove(&s.rec[oldest], &s.rec[oldest + 1],
                (size_t)(s.count - oldest - 1) * sizeof(record_t));
        memmove(s.names[oldest], s.names[oldest + 1],
                (size_t)(s.count - oldest - 1) * (ALBUM_ITEM_NAME_MAX + 1));
        s.count--;
    }
    if (evicted[0]) index_write_locked();
    unlock();

    if (evicted[0] && s.cfg.on_evict) s.cfg.on_evict(s.cfg.ud, evicted);
    printf("[store] saved %s (%zu bytes)%s%s\n", realFn, len,
           evicted[0] ? ", evicted " : "", evicted[0] ? evicted : "");
    return 0;
}

int album_store_delete(void *ud, const char *realFn)
{
    (void)ud;
    if (!realFn) return -1;
    lock();
    int idx = find_locked(realFn);
    if (idx < 0) { unlock(); return -1; }
    char path[300];
    path_of(path, sizeof(path), realFn, NULL);
    remove(path);
    memmove(&s.rec[idx], &s.rec[idx + 1], (size_t)(s.count - idx - 1) * sizeof(record_t));
    memmove(s.names[idx], s.names[idx + 1],
            (size_t)(s.count - idx - 1) * (ALBUM_ITEM_NAME_MAX + 1));
    s.count--;
    index_write_locked();
    unlock();
    printf("[store] deleted %s\n", realFn);
    return 0;
}

int album_store_exists(void *ud, const char *realFn)
{
    (void)ud;
    lock();
    int idx = find_locked(realFn);
    unlock();
    return idx >= 0 ? 1 : 0;
}

int album_store_get_record(void *ud, const char *realFn,
                           char *prefix, size_t prefix_cap,
                           char *meta, size_t meta_cap)
{
    (void)ud;
    lock();
    int idx = find_locked(realFn);
    int ok = -1;
    if (idx >= 0) {
        snprintf(prefix, prefix_cap, "%s", s.rec[idx].prefix);
        snprintf(meta, meta_cap, "%s", s.rec[idx].meta);
        ok = 0;
    }
    unlock();
    return ok;
}

int album_store_get_title(const char *realFn, char *out, size_t cap)
{
    if (!realFn || !out || cap == 0) return -1;
    out[0] = '\0';
    lock();
    int idx = find_locked(realFn);
    if (idx >= 0) snprintf(out, cap, "%s", s.rec[idx].title);
    unlock();
    return idx >= 0 ? 0 : -1;
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

int album_store_list(char names[][ALBUM_ITEM_NAME_MAX + 1], int max)
{
    lock();
    int n = (s.count < max) ? s.count : max;
    for (int i = 0; i < n; ++i) {
        memcpy(names[i], s.names[i], ALBUM_ITEM_NAME_MAX + 1);
    }
    unlock();
    qsort(names, (size_t)n, ALBUM_ITEM_NAME_MAX + 1, cmp_names);
    return n;
}

uint32_t album_store_count(void)
{
    lock();
    uint32_t n = (uint32_t)s.count;
    unlock();
    return n;
}

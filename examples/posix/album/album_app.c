/**
 * @file album_app.c
 * @brief PC photo album device application: DP glue for the frame product
 *        (21/22/32/8/37/101/102), the fileStorageDl worker, cloud album
 *        manifest fetch, and the terminal slideshow.
 *
 * Threading (per the album-client contract):
 *   main thread   - iot_client_process (all MQTT callbacks), reply pump,
 *                   deferred DP echoes/reports, slideshow tick
 *   worker thread - album_dl_process (fragment downloads), tc.init retry,
 *                   cloud album manifest paging
 * Callbacks only set flags or enqueue; MQTT-side state changes happen on
 * the main thread.
 */

#include "album_app.h"
#include "album_store.h"

#include "cJSON.h"
#include "iot_client.h"
#include "iot_dp.h"
#include "log.h"
#include "pal.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

extern const pal_t *tai_pal_posix(void);

#define TAG "album-app"

/* Product DP map (cloud PID must match; see docs in the repo root plan).
 * This PID's schema has no 98/100, so screen/brightness ride the closest
 * existing DPs (the SDK does not enforce the schema's "ro" mode on 8). */
#define DP_SLIDESHOW_SWITCH   21   /* bool  rw  echo                 */
#define DP_SLIDESHOW_INTERVAL 22   /* value rw  echo, 3..86400 s     */
#define DP_PLAY_FILE          32   /* string wr  one-shot, no echo   */
#define DP_SCREEN_SWITCH      8    /* bool  ro  boot always on       */
#define DP_BRIGHTNESS         37   /* value rw  echo, 0..100         */
#define DP_SCREEN_SCHEDULE    101  /* string rw  JSON, invalid->revert */
#define DP_CLOUD_ALBUM        102  /* string rw  fetch, then report  */

static const char *DEFAULT_SCHEMA =
    "["
    "{\"mode\":\"rw\",\"property\":{\"type\":\"bool\"},\"id\":21,\"type\":\"obj\"},"
    "{\"mode\":\"rw\",\"property\":{\"min\":3,\"max\":86400,\"scale\":0,\"step\":1,\"type\":\"value\"},\"id\":22,\"type\":\"obj\"},"
    "{\"mode\":\"wr\",\"property\":{\"maxlen\":64,\"type\":\"string\"},\"id\":32,\"type\":\"obj\"},"
    "{\"mode\":\"rw\",\"property\":{\"type\":\"bool\"},\"id\":8,\"type\":\"obj\"},"
    "{\"mode\":\"rw\",\"property\":{\"min\":0,\"max\":99999,\"scale\":0,\"step\":1,\"type\":\"value\"},\"id\":37,\"type\":\"obj\"},"
    "{\"mode\":\"rw\",\"property\":{\"maxlen\":64,\"type\":\"string\"},\"id\":101,\"type\":\"obj\"},"
    "{\"mode\":\"rw\",\"property\":{\"maxlen\":64,\"type\":\"string\"},\"id\":102,\"type\":\"obj\"}"
    "]";

#define MAX_PHOTOS      300
#define FOLDER_PAGES_MAX 50
#define FOLDER_PAGE_SIZE 10

static volatile int g_running = 1;
static volatile int g_reset;

static iot_client_t  *g_iot;
static album_client_t *g_album;
static album_dl_ctx_t *g_dl;

/* ---- cross-thread pending work (mutex-guarded, consumed on main) -------- */
static struct {
    void *mutex;
    uint8_t echo_dps[8];         /* DP ids to echo (any id)              */
    int    echo_count;
    int query_all;               /* protocol 31 -> full report           */
    int report_album;            /* report 102 (+21 when non-empty)      */
    char album_id[ALBUM_ITEM_NAME_MAX + 1];
    int revert_schedule;         /* invalid 101 -> restore last good     */
    char play_file[ALBUM_ITEM_NAME_MAX + 1];
    int fetch_album;             /* worker: fetch manifest for album_id  */
    int web_reset;               /* 0 none, 1 rebind, 2 factory (viewer) */
    int power_off;               /* viewer: clean shutdown               */
} g_pend;

static void pend_lock(void)   { tai_pal_posix()->mutex_lock(g_pend.mutex); }
static void pend_unlock(void) { tai_pal_posix()->mutex_unlock(g_pend.mutex); }

static void pend_echo(uint8_t dp)
{
    pend_lock();
    if (g_pend.echo_count < (int)(sizeof(g_pend.echo_dps) /
                                  sizeof(g_pend.echo_dps[0]))) {
        g_pend.echo_dps[g_pend.echo_count++] = dp;
    }
    pend_unlock();
}

static struct {
    char names[MAX_PHOTOS][ALBUM_ITEM_NAME_MAX + 1];
    int  count;
    int  idx;
    char cloud_set[MAX_PHOTOS][ALBUM_ITEM_NAME_MAX + 1];
    int  cloud_count;
    char album_id[ALBUM_ITEM_NAME_MAX + 1];
    uint64_t last_tick_ms;
    uint64_t snap_sec;
} g_show;

/* Apply a cloud manifest (already filtered to existing files). */
static void show_apply_cloud(const char names[][ALBUM_ITEM_NAME_MAX + 1], int n)
{
    g_show.cloud_count = n;
    for (int i = 0; i < n; ++i) {
        memcpy(g_show.cloud_set[i], names[i], ALBUM_ITEM_NAME_MAX + 1);
    }
    g_show.idx = 0;
}

static const char *show_current(void)
{
    if (g_show.cloud_count > 0) {
        return g_show.cloud_set[g_show.idx % g_show.cloud_count];
    }
    if (g_show.count > 0) {
        return g_show.names[g_show.idx % g_show.count];
    }
    return NULL;
}

static void show_advance(void)
{
    int n = (g_show.cloud_count > 0) ? g_show.cloud_count : g_show.count;
    if (n > 0) g_show.idx = (g_show.idx + 1) % n;
}

static void show_refresh_local(void)
{
    g_show.count = album_store_list(g_show.names, MAX_PHOTOS);
}

/* ---- viewer (UI) actions: queued here, applied on the main loop --------- */

enum { UI_ACT_SET_DP = 0, UI_ACT_DELETE = 1, UI_ACT_PLAY = 2 };

typedef struct {
    uint8_t kind;
    uint8_t dp;
    char val[32];
    char name[ALBUM_ITEM_NAME_MAX + 1];
} ui_action_t;

static struct {
    ui_action_t slot[8];
    int head, tail;
    char *json;             /* cached snapshot; NULL until built */
    int json_len;
} g_ui;

static int ui_queue(const ui_action_t *a)
{
    int rc = -1;
    pend_lock();
    int next = (g_ui.head + 1) % 8;
    if (next != g_ui.tail) {
        g_ui.slot[g_ui.head] = *a;
        g_ui.head = next;
        rc = 0;
    }
    pend_unlock();
    return rc;
}

static int ui_cb_set_dp(uint8_t dp, const char *value)
{
    /* The viewer may only flip what a local user can touch on the frame. */
    if ((dp != DP_SCREEN_SWITCH && dp != DP_BRIGHTNESS) || !value || !value[0] ||
        !g_pend.mutex) {
        return -1;
    }
    ui_action_t a = { .kind = UI_ACT_SET_DP, .dp = dp };
    snprintf(a.val, sizeof(a.val), "%s", value);
    return ui_queue(&a);
}

static int ui_cb_delete(const char *name)
{
    if (!name || !name[0] || strlen(name) > ALBUM_ITEM_NAME_MAX || !g_pend.mutex) return -1;
    ui_action_t a = { .kind = UI_ACT_DELETE };
    snprintf(a.name, sizeof(a.name), "%s", name);
    return ui_queue(&a);
}

static int ui_cb_play(const char *name)
{
    if (!name || !name[0] || strlen(name) > ALBUM_ITEM_NAME_MAX || !g_pend.mutex) return -1;
    ui_action_t a = { .kind = UI_ACT_PLAY };
    snprintf(a.name, sizeof(a.name), "%s", name);
    return ui_queue(&a);
}

static int ui_cb_snapshot(char *buf, size_t cap)
{
    int n = -1;
    pend_lock();
    if (g_ui.json && g_ui.json_len > 0 && (size_t)g_ui.json_len < cap) {
        memcpy(buf, g_ui.json, (size_t)g_ui.json_len);
        buf[g_ui.json_len] = '\0';
        n = g_ui.json_len;
    }
    pend_unlock();
    return n;
}

static const char *g_album_dir;

/* Build the viewer snapshot (main thread, ~1 Hz). */
static void ui_snapshot_build(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return;

    cJSON *dps = cJSON_AddObjectToObject(root, "dps");
    iot_dp_value_t v;
    const struct { uint8_t dp; const char *key; } map[] = {
        {DP_SLIDESHOW_SWITCH, "21"}, {DP_SLIDESHOW_INTERVAL, "22"},
        {DP_SCREEN_SWITCH, "8"},     {DP_BRIGHTNESS, "37"},
        {DP_SCREEN_SCHEDULE, "101"}, {DP_CLOUD_ALBUM, "102"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); ++i) {
        if (iot_dp_get(g_iot, map[i].dp, &v) != OPRT_OK) continue;
        if (v.type == IOT_DP_TYPE_BOOL) cJSON_AddBoolToObject(dps, map[i].key, v.value.boolean);
        else if (v.type == IOT_DP_TYPE_VALUE) cJSON_AddNumberToObject(dps, map[i].key, v.value.integer);
        else if (v.type == IOT_DP_TYPE_STRING) cJSON_AddStringToObject(dps, map[i].key, v.value.string);
    }

    const char *cur = show_current();
    if (cur) cJSON_AddStringToObject(root, "current", cur);

    cJSON *photos = cJSON_AddArrayToObject(root, "photos");
    cJSON *titles = cJSON_AddObjectToObject(root, "titles");
    for (int i = 0; i < g_show.count; ++i) {
        cJSON_AddItemToArray(photos, cJSON_CreateString(g_show.names[i]));
        char title[ALBUM_DL_MAX_TITLE + 1];
        if (album_store_get_title(g_show.names[i], title, sizeof(title)) == 0 && title[0]) {
            cJSON_AddStringToObject(titles, g_show.names[i], title);
        }
    }
    if (g_show.cloud_count > 0 || g_show.album_id[0]) {
        cJSON *set = cJSON_AddArrayToObject(root, "cloudSet");
        for (int i = 0; i < g_show.cloud_count; ++i) {
            cJSON_AddItemToArray(set, cJSON_CreateString(g_show.cloud_set[i]));
        }
        cJSON_AddStringToObject(root, "cloudId", g_show.album_id);
    }
    cJSON_AddNumberToObject(root, "count", g_show.count);

    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return;
    pend_lock();
    cJSON_free(g_ui.json);
    g_ui.json = text;
    g_ui.json_len = (int)strlen(text);
    pend_unlock();
}

/* ---- slideshow state (main thread only) --------------------------------- */

static int schedule_json_valid(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return 0;
    const cJSON *enabled = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    const cJSON *start = cJSON_GetObjectItemCaseSensitive(root, "start");
    const cJSON *end = cJSON_GetObjectItemCaseSensitive(root, "end");
    int ok = cJSON_IsBool(enabled) && cJSON_IsString(start) && cJSON_IsString(end) &&
             strlen(start->valuestring) == 5 && strlen(end->valuestring) == 5;
    cJSON_Delete(root);
    return ok;
}

/* ---- MQTT callback (process thread): route and defer --------------------- */

static void on_mqtt_message(const char *topic, size_t topic_len,
                            const uint8_t *data, size_t data_len)
{
    album_dl_mqtt_message(g_dl, topic, topic_len, data, data_len);

    /* Protocol 31 (DP query): reply with the full set from the main loop. */
    if (data && data_len < 8192) {
        cJSON *root = cJSON_ParseWithLength((const char *)data, data_len);
        if (root) {
            const cJSON *proto = cJSON_GetObjectItemCaseSensitive(root, "protocol");
            if (cJSON_IsNumber(proto) && proto->valueint == 31) {
                pend_lock();
                g_pend.query_all = 1;
                pend_unlock();
            }
            cJSON_Delete(root);
        }
    }
}

static void on_dp_downlink(uint8_t dp_id, const iot_dp_value_t *value, void *user_data)
{
    (void)user_data;
    switch (dp_id) {
    case DP_SLIDESHOW_SWITCH:
    case DP_SLIDESHOW_INTERVAL:
    case DP_BRIGHTNESS:
    case DP_SCREEN_SWITCH:
        pend_echo(dp_id);
        if (dp_id == DP_SLIDESHOW_SWITCH && value->type == IOT_DP_TYPE_BOOL) {
            printf("[%s] slideshow %s\n", TAG, value->value.boolean ? "ON" : "OFF");
        }
        break;
    case DP_SCREEN_SCHEDULE:
        if (value->type == IOT_DP_TYPE_STRING &&
            !schedule_json_valid(value->value.string)) {
            /* Documented contract: invalid schedule JSON is discarded whole.
             * The dispatch already stored it, so restore the last good value
             * from the main loop. */
            printf("[%s] schedule JSON invalid; discarding\n", TAG);
            pend_lock();
            g_pend.revert_schedule = 1;
            pend_unlock();
        } else {
            pend_echo(dp_id);
        }
        break;
    case DP_PLAY_FILE:
        /* One-shot command: no echo; slideshow jumps to the named photo. */
        if (value->type == IOT_DP_TYPE_STRING) {
            pend_lock();
            snprintf(g_pend.play_file, sizeof(g_pend.play_file), "%s", value->value.string);
            pend_unlock();
        }
        break;
    case DP_CLOUD_ALBUM:
        if (value->type == IOT_DP_TYPE_STRING) {
            pend_lock();
            snprintf(g_pend.album_id, sizeof(g_pend.album_id), "%s", value->value.string);
            g_pend.fetch_album = 1;
            pend_unlock();
        }
        break;
    default:
        break;
    }
}

/* ---- worker: tc.init retry, events, manifest fetch ----------------------- */

static uint8_t *g_dl_buf;

static void on_evict(void *ud, const char *realFn)
{
    (void)ud;
    /* Queue-only path: safe on the worker thread. */
    album_dl_report_delete(g_dl, realFn);
}

static void fetch_cloud_album(const char *album_id)
{
    static char names[MAX_PHOTOS][ALBUM_ITEM_NAME_MAX + 1];
    int n = 0;
    uint32_t cursor = 0;
    int ok = 1;

    for (int page = 0; page < FOLDER_PAGES_MAX; ++page) {
        album_folder_page_t fp;
        if (album_atop_folder_item_page(g_album, album_id, cursor,
                                        FOLDER_PAGE_SIZE, &fp, NULL) != OPRT_OK) {
            ok = 0;
            break;
        }
        for (uint32_t i = 0; i < fp.count && n < MAX_PHOTOS; ++i) {
            if (album_store_exists(NULL, fp.items[i].name)) {
                memcpy(names[n++], fp.items[i].name, ALBUM_ITEM_NAME_MAX + 1);
            }
        }
        cursor = fp.next_cursor_id;
        album_folder_page_free(g_album, &fp);
        if (cursor == 0) break;
    }

    if (!ok) {
        /* Any page fails: keep the old set (documented contract). */
        printf("[%s] cloud album manifest fetch FAILED; keeping old set\n", TAG);
        return;
    }
    printf("[%s] cloud album '%s': %d local photos in set\n",
           TAG, album_id, n);
    show_apply_cloud((const char (*)[ALBUM_ITEM_NAME_MAX + 1])names, n);

    pend_lock();
    snprintf(g_pend.album_id, sizeof(g_pend.album_id), "%s", album_id);
    g_pend.report_album = 1;
    pend_unlock();
}

static void *album_worker(void *arg)
{
    (void)arg;
    const pal_t *pal = tai_pal_posix();

    album_dl_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.skill.resolution = "1920*1080";
    cfg.skill.max_fs = 2u * 1024u * 1024u;
    cfg.skill.max_fc = MAX_PHOTOS;
    cfg.dl_buf_cap = album_dl_buffer_size(cfg.skill.max_fs);
    cfg.dl_buf = (uint8_t *)pal->malloc(cfg.dl_buf_cap);
    cfg.store_save = album_store_save;
    cfg.store_delete = album_store_delete;
    cfg.store_exists = album_store_exists;
    cfg.store_get_record = album_store_get_record;
    g_dl_buf = cfg.dl_buf;

    /* tc.init with backoff: a rebind makes the cloud's key lag, which
     * surfaces as a rejection — keep retrying while the demo runs. */
    int attempt = 0;
    while (g_running && !g_dl) {
        ++attempt;
        int rc = album_dl_start(g_album, &cfg, &g_dl);
        if (rc == OPRT_OK) break;
        printf("[%s] tc.init failed (%d), attempt %d\n", TAG, rc, attempt);
        pal->sleep_ms(attempt == 1 ? 5000 : 10000);
    }
    if (!g_dl) {
        pal->free(g_dl_buf);
        g_dl_buf = NULL;
        return NULL;
    }

    while (g_running) {
        int did = album_dl_process(g_dl);

        pend_lock();
        int fetch = g_pend.fetch_album;
        char id[ALBUM_ITEM_NAME_MAX + 1];
        snprintf(id, sizeof(id), "%s", g_pend.album_id);
        if (fetch) g_pend.fetch_album = 0;
        pend_unlock();
        if (fetch) fetch_cloud_album(id);

        if (!did) pal->sleep_ms(20);
    }
    return NULL;
}

/* ---- persistence (dp-management pattern) --------------------------------- */

static const char *ALBUM_DP_STATE = "album_dp_state.json";
static const char *ALBUM_SCHEMA = "album_schema.json";

static char *read_text_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 256 * 1024) { fclose(f); return NULL; }
    char *buf = (char *)malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    return buf;
}

static void write_text_file(const char *path, const char *text)
{
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    if (rename(tmp, path) != 0) {
        remove(path);
        rename(tmp, path);
    }
}

static void on_dp_save(const char *dp_state_json, void *user_data)
{
    (void)user_data;
    write_text_file(ALBUM_DP_STATE, dp_state_json);
}

static void on_schema_update(const char *schema_id, const char *new_schema, void *user_data)
{
    (void)schema_id; (void)user_data;
    write_text_file(ALBUM_SCHEMA, new_schema);
}

static void on_reset(iot_reset_type_t type, void *user_data)
{
    (void)type; (void)user_data;
    printf("[%s] ** device removed from cloud **\n", TAG);
    g_reset = 1;
    g_running = 0;
}

static void on_signal(int sig) { (void)sig; g_running = 0; }

/* ---- main loop ------------------------------------------------------------ */

int album_app_run(const char *devid, const char *secret_key,
                  const char *local_key, const char *album_dir,
                  const char *schema_id)
{
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (iot_init_default() != OPRT_OK) {
        fprintf(stderr, "[%s] iot_init_default failed\n", TAG);
        return 1;
    }
    const pal_t *pal = tai_pal_posix();

    album_store_cfg_t store_cfg;
    memset(&store_cfg, 0, sizeof(store_cfg));
    snprintf(store_cfg.dir, sizeof(store_cfg.dir), "%s", album_dir);
    store_cfg.max_files = MAX_PHOTOS;
    store_cfg.pal = pal;
    store_cfg.on_evict = on_evict;
    if (album_store_init(&store_cfg) != 0) {
        fprintf(stderr, "[%s] album store init failed (%s)\n", TAG, album_dir);
        return 1;
    }

    /* The pend mutex outlives one run: the viewer thread (owned by
     * album_demo_main) may call the ui hooks between runs, so it is created
     * once and never destroyed here. */
    if (!g_pend.mutex) {
        g_pend.mutex = pal->mutex_create();
        if (!g_pend.mutex) return 1;
    }
    /* Drop anything queued against a previous run of this process. */
    {
        void *m = g_pend.mutex;
        memset(&g_pend, 0, sizeof(g_pend));
        g_pend.mutex = m;
    }
    pend_lock();
    cJSON_free(g_ui.json);
    g_ui.json = NULL;
    g_ui.json_len = 0;
    g_ui.head = g_ui.tail = 0;
    pend_unlock();

    char *schema = read_text_file(ALBUM_SCHEMA);
    char *dp_state = read_text_file(ALBUM_DP_STATE);

    iot_client_config_t cfg = {
        .mqtt_disable_auto_connect = true,   /* this demo owns the connect loop */
        .message_callback = on_mqtt_message,
        .reset_callback = on_reset,
        .schema = schema ? schema : DEFAULT_SCHEMA,
        .schema_id = (schema_id && schema_id[0]) ? schema_id : NULL,
        .dp_state = dp_state,
    };
    strncpy(cfg.devid, devid, sizeof(cfg.devid) - 1);
    strncpy(cfg.secret_key, secret_key, sizeof(cfg.secret_key) - 1);
    strncpy(cfg.local_key, local_key, sizeof(cfg.local_key) - 1);

    g_iot = iot_client_init(&cfg);
    free(schema);
    free(dp_state);
    if (!g_iot) {
        fprintf(stderr, "[%s] iot_client_init failed\n", TAG);
        return 1;
    }
    iot_dp_set_callback(g_iot, on_dp_downlink, NULL);
    iot_dp_set_save_callback(g_iot, on_dp_save, NULL);
    iot_dp_set_schema_update_callback(g_iot, on_schema_update, NULL);

    /* First boot defaults (dirtied, so the first report_all carries them).
     * Screen power (DP 8) is never restored: boot is always screen-on. */
    iot_dp_value_t v;
    if (!dp_state) {
        v.type = IOT_DP_TYPE_BOOL;   v.value.boolean = true;            iot_dp_set(g_iot, DP_SLIDESHOW_SWITCH, &v);
        v.type = IOT_DP_TYPE_VALUE;  v.value.integer = 10;              iot_dp_set(g_iot, DP_SLIDESHOW_INTERVAL, &v);
        v.type = IOT_DP_TYPE_VALUE;  v.value.integer = 100;             iot_dp_set(g_iot, DP_BRIGHTNESS, &v);
        v.type = IOT_DP_TYPE_STRING; v.value.string = (char *)"";       iot_dp_set(g_iot, DP_CLOUD_ALBUM, &v);
    }
    v.type = IOT_DP_TYPE_BOOL; v.value.boolean = true;
    iot_dp_set(g_iot, DP_SCREEN_SWITCH, &v);

    if (album_client_create(g_iot, &g_album) != OPRT_OK) {
        fprintf(stderr, "[%s] album_client_create failed\n", TAG);
        return 1;
    }

    show_refresh_local();
    printf("[%s] album: %u photo(s) in %s\n", TAG, album_store_count(), album_dir);

    g_album_dir = album_dir;

    void *worker = NULL;
    if (pal->thread_create(&worker, album_worker, NULL) != OPRT_OK) {
        fprintf(stderr, "[%s] worker thread failed\n", TAG);
        return 1;
    }

    printf("[%s] running: DPs 21/22/32/8/37/101/102, fileStorageDl pushes, cloud albums\n", TAG);

    int connected = 0;
    int did_boot_resume = 0;
    int web_reset_scope = 0;
    while (g_running) {
        if (!connected) {
            static char mqtt_ca[4096];
            if (!g_iot->mqtt_disable_tls && !g_iot->cacert && g_iot->mqtt_url[0] != '\0') {
                char scheme[8], host[128];
                unsigned port = 0;
                if (sscanf(g_iot->mqtt_url, "%7[^:]://%127[^:]:%u", scheme, host, &port) == 3 &&
                    iot_get_ca_certificate(g_iot, host, (uint16_t)port, mqtt_ca, sizeof(mqtt_ca)) == OPRT_OK) {
                    g_iot->cacert = mqtt_ca;
                }
            }
            if (iot_client_connect(g_iot) == OPRT_OK) {
                connected = 1;
                printf("[%s] MQTT connected; reporting full state\n", TAG);
                iot_dp_report_all(g_iot);
                /* Boot resume (needs_fetch): a persisted DP 102 album id
                 * survived the reboot but the playback set did not —
                 * re-fetch the manifest once the network is up. */
                if (!did_boot_resume) {
                    did_boot_resume = 1;
                    iot_dp_value_t aid;
                    if (iot_dp_get(g_iot, DP_CLOUD_ALBUM, &aid) == OPRT_OK &&
                        aid.type == IOT_DP_TYPE_STRING && aid.value.string[0]) {
                        pend_lock();
                        snprintf(g_pend.album_id, sizeof(g_pend.album_id),
                                 "%s", aid.value.string);
                        g_pend.fetch_album = 1;
                        pend_unlock();
                        printf("[%s] resuming cloud album '%s' from persisted state\n",
                               TAG, aid.value.string);
                    }
                }
            } else {
                /* Stay in the loop: the viewer and local actions keep
                 * working while the cloud is unreachable. */
                pal->sleep_ms(1000);
            }
        }

        if (connected) {
            int rc = iot_client_process(g_iot, 100);
            if (rc != OPRT_OK && rc != OPRT_UNINITIALIZED) {
                printf("[%s] MQTT lost (%d); reconnecting\n", TAG, rc);
                /* Drop the dead session: without this, the next
                 * iot_client_connect() hits "already connected, ignoring"
                 * and every publish on the dead context fails (MQTTNoMemory)
                 * in a hot loop. No `continue` here either -- the pend
                 * drain below must keep running so a viewer 关机 during an
                 * outage is still honored. */
                iot_client_disconnect(g_iot);
                connected = 0;
            } else if (g_dl) {
                album_dl_poll_publish(g_dl);
            }
        }

        /* Viewer actions: local DP changes report immediately (product
         * rule: local brightness/screen changes are reported), local
         * deletes also notify the cloud. */
        for (;;) {
            pend_lock();
            int have = (g_ui.tail != g_ui.head);
            ui_action_t a;
            if (have) {
                a = g_ui.slot[g_ui.tail];
                g_ui.tail = (g_ui.tail + 1) % 8;
            }
            pend_unlock();
            if (!have) break;
            if (a.kind == UI_ACT_SET_DP) {
                iot_dp_value_t nv;
                if (a.dp == DP_SCREEN_SWITCH) {
                    nv.type = IOT_DP_TYPE_BOOL;
                    nv.value.boolean = !strcmp(a.val, "true");
                } else {
                    nv.type = IOT_DP_TYPE_VALUE;
                    nv.value.integer = atoi(a.val);
                    if (nv.value.integer < 0) nv.value.integer = 0;
                    if (nv.value.integer > 100) nv.value.integer = 100;
                }
                int set_rc = iot_dp_set(g_iot, a.dp, &nv);
                if (set_rc == OPRT_OK) {
                    iot_dp_report(g_iot, a.dp, &nv);
                    printf("[%s] local change: DP %u -> %s\n", TAG, a.dp, a.val);
                } else {
                    printf("[%s] local change rejected: DP %u (rc=%d)\n",
                           TAG, a.dp, set_rc);
                }
            } else if (a.kind == UI_ACT_DELETE) {
                if (album_store_delete(NULL, a.name) == 0) {
                    if (g_dl) album_dl_report_delete(g_dl, a.name);
                    show_refresh_local();
                }
            } else if (a.kind == UI_ACT_PLAY) {
                pend_lock();
                snprintf(g_pend.play_file, sizeof(g_pend.play_file), "%s", a.name);
                pend_unlock();
            }
        }

        pend_lock();
        uint8_t echo[8];
        int echo_n = g_pend.echo_count;
        memcpy(echo, g_pend.echo_dps, sizeof(echo));
        g_pend.echo_count = 0;
        int query_all = g_pend.query_all; g_pend.query_all = 0;
        int report_album = g_pend.report_album; g_pend.report_album = 0;
        char album_id[ALBUM_ITEM_NAME_MAX + 1];
        snprintf(album_id, sizeof(album_id), "%s", g_pend.album_id);
        int revert = g_pend.revert_schedule; g_pend.revert_schedule = 0;
        char play[ALBUM_ITEM_NAME_MAX + 1];
        snprintf(play, sizeof(play), "%s", g_pend.play_file);
        g_pend.play_file[0] = '\0';
        int web_reset = g_pend.web_reset;
        g_pend.web_reset = 0;
        int power_off = g_pend.power_off;
        g_pend.power_off = 0;
        pend_unlock();
        if (web_reset) {
            web_reset_scope = web_reset;
            g_running = 0;
        }
        if (power_off) g_running = 0;

        if (query_all) {
            printf("[%s] protocol 31 -> full report\n", TAG);
            iot_dp_report_all(g_iot);
        }
        for (int i = 0; i < echo_n; ++i) {
            iot_dp_value_t cur;
            if (iot_dp_get(g_iot, echo[i], &cur) == OPRT_OK) {
                iot_dp_report(g_iot, echo[i], &cur);
                printf("[%s] echoed DP %u\n", TAG, echo[i]);
            }
        }
        if (revert) {
            /* Restore a valid schedule (invalid JSON was discarded whole). */
            iot_dp_value_t def;
            def.type = IOT_DP_TYPE_STRING;
            def.value.string = (char *)"{\"enabled\":false,\"start\":\"00:00\",\"end\":\"00:00\"}";
            iot_dp_set(g_iot, DP_SCREEN_SCHEDULE, &def);
            printf("[%s] schedule reverted\n", TAG);
        }
        if (report_album) {
            iot_dp_value_t idv = { .type = IOT_DP_TYPE_STRING, .value.string = album_id };
            iot_dp_report(g_iot, DP_CLOUD_ALBUM, &idv);
            if (album_id[0]) {
                /* Non-empty album forces the slideshow on (product rule). */
                iot_dp_value_t on = { .type = IOT_DP_TYPE_BOOL, .value.boolean = true };
                iot_dp_set(g_iot, DP_SLIDESHOW_SWITCH, &on);
                iot_dp_report(g_iot, DP_SLIDESHOW_SWITCH, &on);
            }
            snprintf(g_show.album_id, sizeof(g_show.album_id), "%s", album_id);
            if (!album_id[0]) {
                g_show.cloud_count = 0;   /* "" = play everything */
                g_show.idx = 0;
            }
            printf("[%s] cloud album applied: '%s'\n", TAG, album_id);
        }
        if (play[0]) {
            /* Point-play: locate the name in the active sequence. */
            int n = (g_show.cloud_count > 0) ? g_show.cloud_count : g_show.count;
            const char (*set)[ALBUM_ITEM_NAME_MAX + 1] =
                (g_show.cloud_count > 0) ? g_show.cloud_set : g_show.names;
            int found = -1;
            for (int i = 0; i < n; ++i) {
                if (!strcmp(set[i], play)) { found = i; break; }
            }
            if (found >= 0) {
                g_show.idx = found;
                printf("[%s] point-play -> %s\n", TAG, show_current());
            } else {
                printf("[%s] point-play '%s' not in album\n", TAG, play);
            }
        }

        /* Slideshow tick. */
        uint64_t now = (uint64_t)time(NULL);
        if (g_show.last_tick_ms == 0) g_show.last_tick_ms = pal->time_ms();
        iot_dp_value_t sw, screen, ivl;
        int sw_on = (iot_dp_get(g_iot, DP_SLIDESHOW_SWITCH, &sw) == OPRT_OK &&
                     sw.type == IOT_DP_TYPE_BOOL && sw.value.boolean);
        int screen_on = (iot_dp_get(g_iot, DP_SCREEN_SWITCH, &screen) == OPRT_OK &&
                         screen.type == IOT_DP_TYPE_BOOL && screen.value.boolean);
        int interval = 10;
        if (iot_dp_get(g_iot, DP_SLIDESHOW_INTERVAL, &ivl) == OPRT_OK &&
            ivl.type == IOT_DP_TYPE_VALUE && ivl.value.integer >= 3) {
            interval = (int)ivl.value.integer;
        }
        if (sw_on && screen_on &&
            pal->time_ms() - g_show.last_tick_ms >= (uint64_t)interval * 1000u) {
            g_show.last_tick_ms = pal->time_ms();
            show_refresh_local();
            show_advance();
            const char *cur = show_current();
            if (cur) printf("[%s] slideshow -> %s\n", TAG, cur);
        }

        /* Snapshot last, so it already reflects this pass's point-plays and
         * slideshow moves; re-read the store (worker saves don't notify). */
        if ((uint64_t)time(NULL) != g_show.snap_sec) {
            g_show.snap_sec = (uint64_t)time(NULL);
            show_refresh_local();
            ui_snapshot_build();
        }
    }

    printf("[%s] stopping\n", TAG);
    if (g_dl) album_dl_poll_publish(g_dl);
    pal->thread_join(worker);
    if (g_dl) album_dl_stop(g_dl);
    if (g_dl_buf) pal->free(g_dl_buf);
    album_client_destroy(g_album);
    if (web_reset_scope) {
        /* Reset last: iot_client_reset destroys the client, so nothing may
         * touch g_iot after it. On failure the client survives. */
        char ecode[64] = {0};
        iot_reset_scope_t scope = (web_reset_scope == 2) ? IOT_RESET_FACTORY
                                                         : IOT_RESET_UNBIND_ONLY;
        int rr = iot_client_reset(g_iot, scope, ecode, sizeof(ecode));
        if (rr == OPRT_OK) {
            g_iot = NULL;
            /* log_tag_* (not printf) so the reset verdict lands in the tee
             * log file, not only on the redirected stdout. */
            log_tag_info("album-app", "cloud %s complete",
                         web_reset_scope == 2 ? "factory reset" : "unbind");
        } else {
            log_tag_warn("album-app",
                         "cloud reset failed (%d, code='%s'); wiping local state anyway",
                         rr, ecode);
        }
    }
    if (g_iot) iot_client_deinit(g_iot);
    album_store_deinit();
    pend_lock();
    cJSON_free(g_ui.json);
    g_ui.json = NULL;
    g_ui.json_len = 0;
    pend_unlock();
    if (g_reset) return 2;
    if (web_reset_scope) return 3;
    return 0;
}

/* ---- viewer hooks (called from the UI thread in any phase) ---------------- */

int album_app_ui_snapshot(char *buf, size_t cap) { return ui_cb_snapshot(buf, cap); }
int album_app_ui_set_dp(uint8_t dp, const char *value) { return ui_cb_set_dp(dp, value); }
int album_app_ui_delete(const char *name) { return ui_cb_delete(name); }
int album_app_ui_play(const char *name) { return ui_cb_play(name); }
const char *album_app_ui_album_dir(void) { return g_album_dir; }

int album_app_request_reset(int factory)
{
    if (!g_pend.mutex) return -1;
    pend_lock();
    g_pend.web_reset = factory ? 2 : 1;
    pend_unlock();
    return 0;
}

int album_app_request_power_off(void)
{
    if (!g_pend.mutex) return -1;
    pend_lock();
    g_pend.power_off = 1;
    pend_unlock();
    return 0;
}

void album_app_wipe_local_state(void) { remove(ALBUM_DP_STATE); }

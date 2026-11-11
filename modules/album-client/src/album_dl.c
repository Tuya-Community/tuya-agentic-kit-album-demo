/**
 * @file album_dl.c
 * @brief fileStorageDl event machine: MQTT protocol-64 downlink events in,
 *        protocol-65 replies out, fragments downloaded and stored via the
 *        app's storage callbacks.
 *
 * Threading (three roles, no module-owned threads — the app wires them):
 *  - MQTT thread:   album_dl_mqtt_message() — parse, filter, enqueue. Fast.
 *  - worker thread: album_dl_process() — handle ONE event per call (may
 *                   block on fragment downloads); poll with pal->sleep_ms.
 *  - main thread:   album_dl_poll_publish() — pump queued replies through
 *                   iot_client_publish(). Never publish from the MQTT
 *                   callback: coreMQTT is not reentrant, and a reply sent
 *                   inline would interleave with the receive loop's writes.
 *
 * Wire shapes (protocol numbers, reply envelope, per-event semantics) are
 * real-device facts from the tuya-agentic-ac79 port — see CONTEXT.md.
 */

#include "album_internal.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MQTT_PROTOCOL_FILE_STORAGE_DL 64
/* Photo-frame product family reply protocol. The printer family uses 19;
 * the tc service dispatches by this number — see CONTEXT.md. */
#define MQTT_PROTOCOL_DEVICE_RESPONSE 65

#define ALBUM_DL_MAX_FRAGS 64

struct album_dl_ctx {
    album_client_t    *album;   /* borrowed */
    iot_client_t      *iot;     /* album->iot, borrowed */
    const pal_t       *pal;
    album_dl_config_t  cfg;     /* copied; buffer + callbacks stay caller-owned */
    uint8_t            tckey[ALBUM_TC_KEY_LEN];
    char              *evq[ALBUM_DL_EVENT_QUEUE_DEPTH];
    int                ev_head, ev_tail;
    char              *pubq[ALBUM_DL_REPLY_QUEUE_DEPTH];
    int                pub_head, pub_tail;
    void              *mutex;
};

/* ------------------------------------------------------------------------- */
/* Ring buffers (mutex-guarded; one producer and one consumer per queue)     */
/* ------------------------------------------------------------------------- */

static char *q_take(char **slot, int *head, int *tail, int depth)
{
    if (*tail == *head) return NULL;
    char *item = slot[*tail];
    slot[*tail] = NULL;
    *tail = (*tail + 1) % depth;
    return item;
}

static int q_put(char **slot, int *head, int *tail, int depth, char *item)
{
    int next = (*head + 1) % depth;
    if (next == *tail) return -1;   /* full */
    slot[*head] = item;
    *head = next;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Reply builder: protocol-65 envelope, ac79 field set                        */
/* ------------------------------------------------------------------------- */

/* sid is a string on the real cloud, but probe traffic has shown pure
 * numbers; mirror either as a string. */
static void add_sid_mirror(cJSON *reply, const cJSON *event_data)
{
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(event_data, "sid");
    if (cJSON_IsString(sid) && sid->valuestring) {
        cJSON_AddStringToObject(reply, "sid", sid->valuestring);
    } else if (cJSON_IsNumber(sid)) {
        char *num = cJSON_Print(sid);
        cJSON_AddStringToObject(reply, "sid", num ? num : "");
        cJSON_free(num);
    } else {
        cJSON_AddStringToObject(reply, "sid", "");
    }
}

static int enqueue_reply_data(album_dl_ctx_t *ctx, const cJSON *event_data,
                              const char *event, int code, const char *realFn)
{
    cJSON *reply = cJSON_CreateObject();
    if (!reply) return OPRT_MALLOC_FAILED;
    bool ok = cJSON_AddStringToObject(reply, "reqType", "fileStorageDl") != NULL;
    if (ok) {
        add_sid_mirror(reply, event_data);
        ok = cJSON_AddStringToObject(reply, "event", event) != NULL &&
             cJSON_AddNumberToObject(reply, "code", code) != NULL;
    }
    if (ok) {
        const cJSON *prefix = cJSON_GetObjectItemCaseSensitive(event_data, "prefix");
        if (cJSON_IsString(prefix) && prefix->valuestring) {
            ok = cJSON_AddStringToObject(reply, "prefix", prefix->valuestring) != NULL;
        }
    }
    if (ok && realFn) {
        ok = cJSON_AddStringToObject(reply, "realFn", realFn) != NULL;
    }
    if (ok) {
        const cJSON *meta = cJSON_GetObjectItemCaseSensitive(event_data, "meta");
        if (cJSON_IsString(meta) && meta->valuestring[0]) {
            ok = cJSON_AddStringToObject(reply, "meta", meta->valuestring) != NULL;
        }
    }
    char *payload = ok ? cJSON_PrintUnformatted(reply) : NULL;
    cJSON_Delete(reply);
    if (!payload) return OPRT_MALLOC_FAILED;

    cJSON *envelope = cJSON_CreateObject();
    if (!envelope) { cJSON_free(payload); return OPRT_MALLOC_FAILED; }
    uint32_t t = (uint32_t)(ctx->pal->wal_clock_time() / 1000u);
    if (!cJSON_AddNumberToObject(envelope, "protocol", MQTT_PROTOCOL_DEVICE_RESPONSE) ||
        !cJSON_AddNumberToObject(envelope, "t", (double)t)) {
        cJSON_Delete(envelope);
        return OPRT_MALLOC_FAILED;
    }
    cJSON *data = cJSON_Parse(payload);
    cJSON_free(payload);
    if (!data || !cJSON_AddItemToObject(envelope, "data", data)) {
        cJSON_Delete(data);
        cJSON_Delete(envelope);
        return OPRT_MALLOC_FAILED;
    }
    char *out = cJSON_PrintUnformatted(envelope);
    cJSON_Delete(envelope);
    if (!out) return OPRT_MALLOC_FAILED;

    ctx->pal->mutex_lock(ctx->mutex);
    int full = q_put(ctx->pubq, &ctx->pub_head, &ctx->pub_tail,
                     ALBUM_DL_REPLY_QUEUE_DEPTH, out);
    ctx->pal->mutex_unlock(ctx->mutex);
    if (full) {
        log_tag_warn("album", "reply queue full; %s reply dropped", event);
        cJSON_free(out);
        return OPRT_COMMUNICATION_ERROR;
    }
    return OPRT_OK;
}

/* Device-initiated delete report: no inbound event, so the fields come from
 * the persisted record. Shape per the product protocol doc. */
static int enqueue_delete_report(album_dl_ctx_t *ctx, const char *realFn,
                                 const char *prefix, const char *meta)
{
    cJSON *reply = cJSON_CreateObject();
    if (!reply) return OPRT_MALLOC_FAILED;
    bool ok = cJSON_AddStringToObject(reply, "reqType", "fileStorageDl") != NULL &&
              cJSON_AddStringToObject(reply, "prefix", prefix) != NULL;
    if (ok && meta[0]) {
        ok = cJSON_AddStringToObject(reply, "meta", meta) != NULL;
    }
    ok = ok && cJSON_AddStringToObject(reply, "event", "delete") != NULL &&
         cJSON_AddNumberToObject(reply, "code", 0) != NULL &&
         cJSON_AddStringToObject(reply, "realFn", realFn) != NULL;
    char *payload = ok ? cJSON_PrintUnformatted(reply) : NULL;
    cJSON_Delete(reply);
    if (!payload) return OPRT_MALLOC_FAILED;

    cJSON *envelope = cJSON_CreateObject();
    if (!envelope) { cJSON_free(payload); return OPRT_MALLOC_FAILED; }
    uint32_t t = (uint32_t)(ctx->pal->wal_clock_time() / 1000u);
    if (!cJSON_AddNumberToObject(envelope, "protocol", MQTT_PROTOCOL_DEVICE_RESPONSE) ||
        !cJSON_AddNumberToObject(envelope, "t", (double)t)) {
        cJSON_Delete(envelope);
        return OPRT_MALLOC_FAILED;
    }
    cJSON *data = cJSON_Parse(payload);
    cJSON_free(payload);
    if (!data || !cJSON_AddItemToObject(envelope, "data", data)) {
        cJSON_Delete(data);
        cJSON_Delete(envelope);
        return OPRT_MALLOC_FAILED;
    }
    char *out = cJSON_PrintUnformatted(envelope);
    cJSON_Delete(envelope);
    if (!out) return OPRT_MALLOC_FAILED;

    ctx->pal->mutex_lock(ctx->mutex);
    int full = q_put(ctx->pubq, &ctx->pub_head, &ctx->pub_tail,
                     ALBUM_DL_REPLY_QUEUE_DEPTH, out);
    ctx->pal->mutex_unlock(ctx->mutex);
    if (full) {
        log_tag_warn("album", "reply queue full; delete report dropped");
        cJSON_free(out);
        return OPRT_COMMUNICATION_ERROR;
    }
    return OPRT_OK;
}

/* ------------------------------------------------------------------------- */
/* uploaded: per-fragment credentials + download + decrypt + assemble + save */
/* ------------------------------------------------------------------------- */

static int fetch_one(album_dl_ctx_t *ctx, const album_storage_config_t *cfg,
                     const char *frag, uint8_t **plain, size_t *plain_len)
{
    if (ctx->cfg.fetch_fragment) {
        return ctx->cfg.fetch_fragment(ctx->cfg.ud, cfg, ctx->tckey, frag,
                                       ctx->cfg.dl_buf, ctx->cfg.dl_buf_cap,
                                       plain, plain_len);
    }
    return album_storage_download_fragment(ctx->album, cfg, ctx->tckey, frag,
                                           ctx->cfg.dl_buf, ctx->cfg.dl_buf_cap,
                                           plain, plain_len);
}

static int valid_realFn(const char *name)
{
    return name && name[0] && strlen(name) <= ALBUM_ITEM_NAME_MAX &&
           !strchr(name, '/') && !strstr(name, "..");
}

static int blob_magic_ok(int file_type, const uint8_t *blob, size_t len)
{
    if (file_type != 0) {  /* mp4: 'ftyp' box at offset 4 */
        return len >= 8 && !memcmp(blob + 4, "ftyp", 4);
    }
    return len >= 2 && blob[0] == 0xFF && blob[1] == 0xD8;   /* JPEG SOI */
}

static int handle_uploaded(album_dl_ctx_t *ctx, const cJSON *data)
{
    const cJSON *frags = cJSON_GetObjectItemCaseSensitive(data, "fragFn");
    const cJSON *ftype = cJSON_GetObjectItemCaseSensitive(data, "fileType");
    const cJSON *rfn   = cJSON_GetObjectItemCaseSensitive(data, "realFn");
    const cJSON *title = cJSON_GetObjectItemCaseSensitive(data, "title");
    const cJSON *prefix = cJSON_GetObjectItemCaseSensitive(data, "prefix");
    const cJSON *meta   = cJSON_GetObjectItemCaseSensitive(data, "meta");

    int file_type = cJSON_IsNumber(ftype) ? ftype->valueint : 0;
    const char *realFn = (cJSON_IsString(rfn) && rfn->valuestring) ? rfn->valuestring : NULL;

    if (!cJSON_IsArray(frags) || !realFn || !valid_realFn(realFn)) {
        log_tag_warn("album", "uploaded event malformed; rejecting");
        return enqueue_reply_data(ctx, data, "downloaded", -1, realFn);
    }
    if (file_type != 0 && !ctx->cfg.skill.allow_mp4) {
        log_tag_warn("album", "video push rejected (mp4 disabled)");
        return enqueue_reply_data(ctx, data, "downloaded", -1, realFn);
    }
    int count = cJSON_GetArraySize(frags);
    if (count < 1 || count > ALBUM_DL_MAX_FRAGS) {
        log_tag_warn("album", "fragment count %d out of range", count);
        return enqueue_reply_data(ctx, data, "downloaded", -1, realFn);
    }

    char title_buf[ALBUM_DL_MAX_TITLE + 1];
    if (cJSON_IsString(title) && title->valuestring) {
        /* The one field whose documented cloud contract is truncation. */
        snprintf(title_buf, sizeof(title_buf), "%s", title->valuestring);
    } else {
        title_buf[0] = '\0';
    }
    const char *prefix_s = (cJSON_IsString(prefix) && prefix->valuestring) ? prefix->valuestring : "";
    const char *meta_s   = (cJSON_IsString(meta) && meta->valuestring) ? meta->valuestring : "";

    uint64_t t_photo = ctx->pal->time_ms();
    uint8_t *part = NULL;
    size_t part_len = 0;
    uint8_t *assembled = NULL;      /* multi-frag accumulation buffer */
    size_t assembled_len = 0;
    const uint8_t *blob = NULL;
    size_t blob_len = 0;
    int rc = OPRT_OK;

    for (int i = 0; i < count; ++i) {
        const cJSON *f = cJSON_GetArrayItem(frags, i);
        if (!cJSON_IsString(f) || !f->valuestring ||
            strchr(f->valuestring, '/') || strstr(f->valuestring, "..")) {
            rc = OPRT_INVALID_PARAMETER;
            break;
        }
        album_storage_config_t scfg;
        uint64_t t_cfg0 = ctx->pal->time_ms();
        if (album_atop_storage_config_get(ctx->album, &scfg, NULL) != OPRT_OK) {
            rc = OPRT_COMMUNICATION_ERROR;
            break;
        }
        log_tag_info("album", "frag %d/%d '%s': config.get=%ums",
                     i + 1, count, f->valuestring,
                     (unsigned)(ctx->pal->time_ms() - t_cfg0));
        part = NULL;
        part_len = 0;
        if (fetch_one(ctx, &scfg, f->valuestring, &part, &part_len) != OPRT_OK) {
            rc = OPRT_COMMUNICATION_ERROR;
            break;
        }
        if (count == 1) {
            blob = part;            /* zero-copy: plaintext lives in dl_buf */
            blob_len = part_len;
            break;
        }
        if (!assembled) {
            assembled = (uint8_t *)ctx->pal->malloc(ctx->cfg.skill.max_fs);
            if (!assembled) { rc = OPRT_MALLOC_FAILED; break; }
        }
        if (assembled_len + part_len > ctx->cfg.skill.max_fs) {
            log_tag_warn("album", "assembled payload %u+%u exceeds max_fs %u; rejecting",
                         (unsigned)assembled_len, (unsigned)part_len,
                         (unsigned)ctx->cfg.skill.max_fs);
            rc = OPRT_INVALID_PARAMETER;
            break;
        }
        memcpy(assembled + assembled_len, part, part_len);
        assembled_len += part_len;
    }

    if (rc == OPRT_OK) {
        if (assembled) { blob = assembled; blob_len = assembled_len; }
        if (!blob || !blob_magic_ok(file_type, blob, blob_len)) {
            log_tag_warn("album", "payload failed the %s magic check",
                         file_type ? "mp4" : "JPEG");
            rc = OPRT_INVALID_RESULT;
        }
    }
    unsigned store_ms = 0;
    if (rc == OPRT_OK) {
        uint64_t t_store0 = ctx->pal->time_ms();
        if (ctx->cfg.store_save(ctx->cfg.ud, realFn, blob, blob_len,
                                prefix_s, meta_s, title_buf) != OPRT_OK) {
            log_tag_warn("album", "store_save rejected %s", realFn);
            rc = OPRT_INVALID_RESULT;
        }
        store_ms = (unsigned)(ctx->pal->time_ms() - t_store0);
    }

    ctx->pal->free(assembled);
    unsigned e2e_ms = (unsigned)(ctx->pal->time_ms() - t_photo);
    unsigned bps = e2e_ms ? (unsigned)((uint64_t)blob_len * 1000u / e2e_ms) : 0u;
    log_tag_info("album",
                 "photo '%s': %d frag(s), %uB plain, store=%ums, e2e=%ums (%uKB/s), rc=%d",
                 realFn, count, (unsigned)blob_len, store_ms, e2e_ms, bps / 1024u,
                 rc == OPRT_OK ? 0 : -1);
    return enqueue_reply_data(ctx, data, "downloaded", rc == OPRT_OK ? 0 : -1, realFn);
}

/* ------------------------------------------------------------------------- */
/* Event dispatch                                                             */
/* ------------------------------------------------------------------------- */

static int handle_event(album_dl_ctx_t *ctx, const cJSON *root)
{
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *event = cJSON_GetObjectItemCaseSensitive(data, "event");
    if (!cJSON_IsString(event) || !event->valuestring) return 0;

    log_tag_info("album", "fileStorageDl event: %s", event->valuestring);
    if (!strcmp(event->valuestring, "start")) {
        return enqueue_reply_data(ctx, data, "startAnswer", 0, NULL);
    }
    if (!strcmp(event->valuestring, "uploaded")) {
        return handle_uploaded(ctx, data);
    }
    if (!strcmp(event->valuestring, "uploadFinished")) {
        return enqueue_reply_data(ctx, data, "downloadFinish", 0, NULL);
    }
    if (!strcmp(event->valuestring, "heartBeat")) {
        return enqueue_reply_data(ctx, data, "heartBeat", 0, NULL);
    }
    if (!strcmp(event->valuestring, "query")) {
        const cJSON *names = cJSON_GetObjectItemCaseSensitive(data, "realFn");
        const cJSON *name = NULL;
        cJSON_ArrayForEach(name, names) {
            if (!cJSON_IsString(name) || !name->valuestring) continue;
            int have = ctx->cfg.store_exists(ctx->cfg.ud, name->valuestring);
            enqueue_reply_data(ctx, data, "query", have ? 1 : 0, name->valuestring);
        }
        return OPRT_OK;
    }
    if (!strcmp(event->valuestring, "delete")) {
        const cJSON *names = cJSON_GetObjectItemCaseSensitive(data, "realFn");
        const cJSON *name = NULL;
        cJSON_ArrayForEach(name, names) {
            if (!cJSON_IsString(name) || !name->valuestring) continue;
            int rc = ctx->cfg.store_delete(ctx->cfg.ud, name->valuestring);
            enqueue_reply_data(ctx, data, "delete", rc == 0 ? 0 : -1, name->valuestring);
        }
        return OPRT_OK;
    }
    /* Unknown events are tolerated silently, matching the SDK's forward-
     * compatibility stance elsewhere. */
    log_tag_warn("album", "unhandled fileStorageDl event %s", event->valuestring);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

int album_dl_start(album_client_t *client, const album_dl_config_t *cfg,
                   album_dl_ctx_t **out)
{
    if (!out) return OPRT_INVALID_PARAMETER;
    *out = NULL;
    if (!client || !cfg || !cfg->dl_buf || cfg->dl_buf_cap == 0 ||
        !cfg->store_save || !cfg->store_delete || !cfg->store_exists) {
        return OPRT_INVALID_PARAMETER;
    }
    album_dl_ctx_t *ctx = (album_dl_ctx_t *)client->pal->malloc(sizeof(*ctx));
    if (!ctx) return OPRT_MALLOC_FAILED;
    memset(ctx, 0, sizeof(*ctx));
    ctx->album = client;
    ctx->iot = client->iot;
    ctx->pal = client->pal;
    ctx->cfg = *cfg;

    ctx->mutex = ctx->pal->mutex_create();
    if (!ctx->mutex) {
        client->pal->free(ctx);
        return OPRT_MALLOC_FAILED;
    }

    /* One attempt: the caller owns retry policy (a rebind makes the tc
     * service's key lag surface as a rejection worth backing off). */
    uint8_t tckey[ALBUM_TC_KEY_LEN];
    int rc = album_atop_tc_init(client, &ctx->cfg.skill, tckey, NULL);
    if (rc != OPRT_OK) {
        log_tag_warn("album", "tc.init failed (%d); event machine not armed", rc);
        ctx->pal->mutex_destroy(ctx->mutex);
        client->pal->free(ctx);
        return rc;
    }
    memcpy(ctx->tckey, tckey, sizeof(ctx->tckey));
    *out = ctx;
    return OPRT_OK;
}

void album_dl_stop(album_dl_ctx_t *ctx)
{
    if (!ctx) return;
    char *item;
    while ((item = q_take(ctx->evq, &ctx->ev_head, &ctx->ev_tail,
                          ALBUM_DL_EVENT_QUEUE_DEPTH)) != NULL) {
        ctx->pal->free(item);
    }
    while ((item = q_take(ctx->pubq, &ctx->pub_head, &ctx->pub_tail,
                          ALBUM_DL_REPLY_QUEUE_DEPTH)) != NULL) {
        ctx->pal->free(item);
    }
    ctx->pal->mutex_destroy(ctx->mutex);
    ctx->pal->free(ctx);
}

void album_dl_mqtt_message(album_dl_ctx_t *ctx, const char *topic,
                           size_t topic_len, const uint8_t *data,
                           size_t data_len)
{
    (void)topic;
    (void)topic_len;
    if (!ctx || !data || data_len == 0) return;

    cJSON *root = cJSON_ParseWithLength((const char *)data, data_len);
    if (!root) return;    /* not JSON (DP frames etc.) — none of ours */
    const cJSON *proto = cJSON_GetObjectItemCaseSensitive(root, "protocol");
    const cJSON *edata = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(edata, "reqType");
    int ours = cJSON_IsNumber(proto) && proto->valueint == MQTT_PROTOCOL_FILE_STORAGE_DL &&
               cJSON_IsString(req) && req->valuestring &&
               !strcmp(req->valuestring, "fileStorageDl");
    if (!ours) { cJSON_Delete(root); return; }

    /* Store the frame text (bounded copy), not the parsed tree: the worker
     * re-parses, keeping the MQTT thread's work bounded and lock-free. */
    char *copy = (char *)ctx->pal->malloc(data_len + 1);
    if (!copy) {
        log_tag_warn("album", "event dropped: out of memory");
        cJSON_Delete(root);
        return;
    }
    memcpy(copy, data, data_len);
    copy[data_len] = '\0';
    cJSON_Delete(root);

    ctx->pal->mutex_lock(ctx->mutex);
    int full = q_put(ctx->evq, &ctx->ev_head, &ctx->ev_tail,
                     ALBUM_DL_EVENT_QUEUE_DEPTH, copy);
    ctx->pal->mutex_unlock(ctx->mutex);
    if (full) {
        log_tag_warn("album", "event queue full; transfer dropped");
        ctx->pal->free(copy);
    }
}

int album_dl_process(album_dl_ctx_t *ctx)
{
    if (!ctx) return OPRT_INVALID_PARAMETER;
    ctx->pal->mutex_lock(ctx->mutex);
    char *json = q_take(ctx->evq, &ctx->ev_head, &ctx->ev_tail,
                        ALBUM_DL_EVENT_QUEUE_DEPTH);
    ctx->pal->mutex_unlock(ctx->mutex);
    if (!json) return 0;

    cJSON *root = cJSON_Parse(json);
    ctx->pal->free(json);
    if (!root) return 0;

    const cJSON *ct = cJSON_GetObjectItemCaseSensitive(root, "t");
    if (cJSON_IsNumber(ct)) {
        int64_t delta = (int64_t)(ctx->pal->wal_clock_time() / 1000u) -
                        (int64_t)ct->valuedouble;
        log_tag_info("album", "event dequeued %llds after cloud t (push+queue+skew)",
                     (long long)delta);
    }

    int rc = handle_event(ctx, root);
    cJSON_Delete(root);
    return rc == OPRT_OK ? 1 : rc;
}

int album_dl_poll_publish(album_dl_ctx_t *ctx)
{
    if (!ctx) return OPRT_INVALID_PARAMETER;
    for (;;) {
        ctx->pal->mutex_lock(ctx->mutex);
        char *json = (ctx->pub_tail != ctx->pub_head) ? ctx->pubq[ctx->pub_tail] : NULL;
        ctx->pal->mutex_unlock(ctx->mutex);
        if (!json) return OPRT_OK;

        int rc = iot_client_publish(ctx->iot, (const uint8_t *)json, strlen(json));
        if (rc != OPRT_OK) {
            /* Keep at the head: a short MQTT outage must not swallow a
             * reply the cloud still needs (ac79 lesson). */
            log_tag_warn("album", "reply publish deferred (rc=%d)", rc);
            return rc;
        }
        ctx->pal->mutex_lock(ctx->mutex);
        q_take(ctx->pubq, &ctx->pub_head, &ctx->pub_tail, ALBUM_DL_REPLY_QUEUE_DEPTH);
        ctx->pal->mutex_unlock(ctx->mutex);
        ctx->pal->free(json);
    }
}

int album_dl_report_delete(album_dl_ctx_t *ctx, const char *realFn)
{
    if (!ctx || !valid_realFn(realFn)) return OPRT_INVALID_PARAMETER;
    if (!ctx->cfg.store_get_record) return OPRT_NOT_SUPPORTED;
    char prefix[ALBUM_DL_MAX_PREFIX_WIRE + 1];
    char meta[ALBUM_DL_MAX_META_WIRE + 1];
    if (ctx->cfg.store_get_record(ctx->cfg.ud, realFn, prefix, sizeof(prefix),
                                  meta, sizeof(meta)) != OPRT_OK) {
        return OPRT_INVALID_RESULT;   /* no cloud record: nothing to report */
    }
    return enqueue_delete_report(ctx, realFn, prefix, meta);
}

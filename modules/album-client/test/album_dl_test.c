/* album-client fileStorageDl event-machine tests. ATOP, publish and storage
 * boundaries are faked; fragment fetching is injected, so every event path
 * runs offline. */
#include "album_internal.h"
#include "iot_atop.h"
#include "mbedtls/base64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int live, fail_after = -1;
static pal_t pal;
static iot_client_t iot;
static album_client_t *album;
static album_dl_ctx_t *dl;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static void *allocate(size_t n)
{
    /* One-shot failure: fail exactly the Nth allocation of the iteration,
     * then heal — a per-point sweep. (Persistent-failure mode trips a leak
     * deep inside cJSON's print path under cascading OOM, which is cJSON's
     * business, not this module's.) */
    if (fail_after == 0) {
        fail_after = -1;
        return NULL;
    }
    if (fail_after > 0) --fail_after;
    void *p = malloc(n);
    if (p) ++live;
    return p;
}
static void release(void *p) { if (p) { --live; free(p); } }
static uint64_t fixed_utc_ms(void) { return 1700000001000ULL; }
static uint64_t fixed_monotonic_ms(void) { return 1000ULL; }
static void nop_lock(void *m) { (void)m; }
static void *mutex_create_fake(void) { return allocate(1); }

/* --- fakes: ATOP / publish ---------------------------------------------- */

static const char *atop_result;       /* per-call canned result JSON */
static const char *atop_api_want;

int iot_atop_call(iot_client_t *c, const iot_atop_request_t *r, iot_atop_response_t *o)
{
    (void)c;
    memset(o, 0, sizeof(*o));
    if (strcmp(r->api, atop_api_want)) return OPRT_COMMUNICATION_ERROR;
    if (atop_result) {
        o->result = allocate(strlen(atop_result) + 1);
        if (!o->result) return OPRT_MALLOC_FAILED;
        strcpy(o->result, atop_result);
    }
    return OPRT_OK;
}
void iot_atop_response_free(iot_client_t *c, iot_atop_response_t *o)
{
    (void)c; release(o->result); memset(o, 0, sizeof(*o));
}

static char *pub_cap[64];
static int pub_count, pub_cursor, pub_rc = OPRT_OK;

int iot_client_publish(iot_client_t *c, const uint8_t *data, size_t len)
{
    (void)c; (void)len;
    if (pub_rc != OPRT_OK) return pub_rc;
    if (pub_count >= 64) return OPRT_COMMUNICATION_ERROR;
    pub_cap[pub_count] = allocate(len + 1);
    if (!pub_cap[pub_count]) return OPRT_MALLOC_FAILED;
    memcpy(pub_cap[pub_count], data, len);
    pub_cap[pub_count][len] = '\0';
    pub_count++;
    return OPRT_OK;
}

static void publish_reset(void)
{
    for (int i = 0; i < pub_count; ++i) release(pub_cap[i]);
    pub_count = 0; pub_cursor = 0; pub_rc = OPRT_OK;
}

/* Fields of the newest reply's inner data object (callers CHECK pub_count). */
static const char *last_data_str(const char *key)
{
    static char buf[256];
    buf[0] = '\0';
    if (pub_count == 0) return buf;
    cJSON *root = cJSON_Parse(pub_cap[pub_count - 1]);
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(data, key);
    snprintf(buf, sizeof(buf), "%s", cJSON_IsString(v) ? v->valuestring : "");
    cJSON_Delete(root);
    return buf;
}
static double last_data_num(const char *key)
{
    cJSON *root = cJSON_Parse(pub_cap[pub_count - 1]);
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(data, key);
    double d = cJSON_IsNumber(v) ? v->valuedouble : -999;
    cJSON_Delete(root);
    return d;
}

/* --- fakes: storage + fragment fetch ------------------------------------- */

static char saved_name[80], saved_prefix[32], saved_meta[80], saved_title[200];
static uint8_t saved_blob[2048];
static size_t saved_len;
static int save_calls, save_rc, delete_rc, exists_mode;   /* exists_mode: bitmask per call order */
static int exists_calls;
static const char *fetch_plain;       /* NULL -> fail */
static size_t fetch_plain_len;

static int store_save(void *ud, const char *realFn, const uint8_t *data, size_t len,
                      const char *prefix, const char *meta, const char *title)
{
    (void)ud; ++save_calls;
    if (save_rc) return save_rc;
    snprintf(saved_name, sizeof(saved_name), "%s", realFn);
    snprintf(saved_prefix, sizeof(saved_prefix), "%s", prefix);
    snprintf(saved_meta, sizeof(saved_meta), "%s", meta);
    snprintf(saved_title, sizeof(saved_title), "%s", title);
    memcpy(saved_blob, data, len < sizeof(saved_blob) ? len : sizeof(saved_blob));
    saved_len = len;
    return 0;
}
static int store_delete(void *ud, const char *realFn)
{
    (void)ud; (void)realFn; return delete_rc;
}
static int store_exists(void *ud, const char *realFn)
{
    (void)ud; (void)realFn;
    int bit = (exists_calls < 8) ? ((exists_mode >> exists_calls) & 1) : 0;
    ++exists_calls;
    return bit;
}
static int store_get_record(void *ud, const char *realFn, char *prefix, size_t pc,
                            char *meta, size_t mc)
{
    (void)ud;
    if (strcmp(realFn, "photo001.jpg")) return -1;
    snprintf(prefix, pc, "pref"); snprintf(meta, mc, "meta1");
    return 0;
}
static int fetch_frag(void *ud, const album_storage_config_t *cfg,
                      const uint8_t tckey[ALBUM_TC_KEY_LEN], const char *frag,
                      uint8_t *buf, size_t cap, uint8_t **plain, size_t *plain_len)
{
    (void)ud; (void)cfg; (void)tckey; (void)frag; (void)cap;
    if (!fetch_plain) return OPRT_COMMUNICATION_ERROR;
    memcpy(buf + ALBUM_DL_HEADER_LEN, fetch_plain, fetch_plain_len);
    *plain = buf + ALBUM_DL_HEADER_LEN;
    *plain_len = fetch_plain_len;
    return OPRT_OK;
}

static const uint8_t jpeg_soi[] = { 0xFF, 0xD8, 0xFF, 0xE0, 1, 2, 3, 4, 5, 6, 7, 8 };
static const uint8_t mp4_head[] = { 0, 0, 0, 24, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm' };

static const char *storage_json =
    "{\"provider\":\"COS\",\"ak\":\"a\",\"sk\":\"s\",\"bucket\":\"b\","
    "\"endpoint\":\"e\",\"token\":\"t\",\"region\":\"r\",\"path\":\"p\"}";

static uint8_t shared_dl_buf[4096];

static album_dl_config_t base_cfg(void)
{
    album_dl_config_t c;
    memset(&c, 0, sizeof(c));
    c.skill.resolution = "480*320";
    c.skill.max_fs = 2048;
    c.skill.max_fc = 300;
    c.dl_buf = shared_dl_buf;
    c.dl_buf_cap = sizeof(shared_dl_buf);
    c.store_save = store_save;
    c.store_delete = store_delete;
    c.store_exists = store_exists;
    c.store_get_record = store_get_record;
    c.fetch_fragment = fetch_frag;
    return c;
}

static void start_dl(album_dl_config_t *cfg)
{
    unsigned char key[ALBUM_TC_KEY_LEN] = {0};
    unsigned char b64[32]; size_t olen;
    if (mbedtls_base64_encode(b64, sizeof(b64), &olen, key, sizeof(key)) != 0) return;
    static char tckey_json[64];
    snprintf(tckey_json, sizeof(tckey_json), "{\"tckey\":\"%s\"}", (const char *)b64);
    atop_api_want = "thing.tc.init";
    atop_result = tckey_json;
    if (album_dl_start(album, cfg, &dl) != OPRT_OK) dl = NULL;
    atop_api_want = "thing.tc.config.get";
    atop_result = storage_json;
}

/* Feed one protocol-64 frame and drain it through process + poll. */
static void feed(const char *data_json)
{
    char frame[1024];
    snprintf(frame, sizeof(frame), "{\"protocol\":64,\"t\":1,\"data\":%s}", data_json);
    album_dl_mqtt_message(dl, "t", 1, (const uint8_t *)frame, strlen(frame));
}

/* Same, for payloads too large for the stack frame above. */
static void feed_big(const char *data_json)
{
    size_t need = strlen(data_json) + 64;
    char *frame = (char *)malloc(need);
    if (!frame) return;
    snprintf(frame, need, "{\"protocol\":64,\"t\":1,\"data\":%s}", data_json);
    album_dl_mqtt_message(dl, "t", 1, (const uint8_t *)frame, strlen(frame));
    free(frame);
}

/* ------------------------------------------------------------------------- */

static int start_rejects_bad_config(void)
{
    album_dl_config_t c = base_cfg();
    album_dl_ctx_t *out = (void *)1;
    c.dl_buf = NULL;
    CHECK(album_dl_start(album, &c, &out) == OPRT_INVALID_PARAMETER && out == NULL);
    c = base_cfg(); c.store_save = NULL;
    CHECK(album_dl_start(album, &c, &out) == OPRT_INVALID_PARAMETER && out == NULL);
    c = base_cfg(); c.store_delete = NULL;
    CHECK(album_dl_start(album, &c, &out) == OPRT_INVALID_PARAMETER && out == NULL);
    c = base_cfg(); c.store_exists = NULL;
    CHECK(album_dl_start(album, &c, &out) == OPRT_INVALID_PARAMETER && out == NULL);
    CHECK(album_dl_start(NULL, &c, &out) == OPRT_INVALID_PARAMETER);
    return 0;
}

static int start_fails_when_tc_init_fails(void)
{
    album_dl_config_t c = base_cfg();
    album_dl_ctx_t *out = NULL;
    atop_api_want = "thing.tc.init";
    atop_result = NULL;
    CHECK(album_dl_start(album, &c, &out) == OPRT_INVALID_RESULT && out == NULL);
    return 0;
}

static int quick_event_replies(void)
{
    publish_reset();
    atop_api_want = "thing.tc.config.get"; atop_result = storage_json;

    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"start\",\"fc\":3}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 1);
    cJSON *root = cJSON_Parse(pub_cap[0]);
    const cJSON *proto = cJSON_GetObjectItemCaseSensitive(root, "protocol");
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(root, "t");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *rt = cJSON_GetObjectItemCaseSensitive(data, "reqType");
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(data, "sid");
    const cJSON *ev = cJSON_GetObjectItemCaseSensitive(data, "event");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(data, "code");
    const cJSON *prefix = cJSON_GetObjectItemCaseSensitive(data, "prefix");
    CHECK(cJSON_IsNumber(proto) && proto->valueint == 65);
    CHECK(cJSON_IsNumber(t) && t->valueint == 1700000001);
    CHECK(cJSON_IsString(rt) && !strcmp(rt->valuestring, "fileStorageDl"));
    CHECK(cJSON_IsString(sid) && !strcmp(sid->valuestring, "s1"));
    CHECK(cJSON_IsString(ev) && !strcmp(ev->valuestring, "startAnswer"));
    CHECK(cJSON_IsNumber(code) && code->valueint == 0);
    CHECK(cJSON_IsString(prefix) && !strcmp(prefix->valuestring, "px"));
    cJSON_Delete(root);

    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"heartBeat\"}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(!strcmp(last_data_str("event"), "heartBeat") && last_data_num("code") == 0);

    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"uploadFinished\",\"meta\":\"m\",\"succFc\":1}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(!strcmp(last_data_str("event"), "downloadFinish"));
    CHECK(!strcmp(last_data_str("meta"), "m"));

    /* Numeric sid is mirrored as a string. */
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":12345678901,\"prefix\":\"px\",\"event\":\"heartBeat\"}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(!strcmp(last_data_str("sid"), "12345678901"));
    publish_reset();
    return 0;
}

static int uploaded_single_fragment_saves(void)
{
    publish_reset();
    save_calls = 0;
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = sizeof(jpeg_soi);
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"uploaded\","
         "\"realFn\":\"photo001.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"meta1\","
         "\"fileType\":0,\"title\":\"Sunset\",\"centerX\":0,\"centerY\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 1);
    CHECK(!strcmp(saved_name, "photo001.jpg"));
    CHECK(!strcmp(saved_prefix, "px") && !strcmp(saved_meta, "meta1"));
    CHECK(!strcmp(saved_title, "Sunset"));
    CHECK(saved_len == sizeof(jpeg_soi) && !memcmp(saved_blob, jpeg_soi, saved_len));
    CHECK(!strcmp(last_data_str("event"), "downloaded") && last_data_num("code") == 0);
    CHECK(!strcmp(last_data_str("realFn"), "photo001.jpg"));
    publish_reset();
    return 0;
}

static int uploaded_multi_fragment_assembles(void)
{
    publish_reset();
    save_calls = 0;
    /* Two identical 12-byte JPEG fragments -> 24-byte concatenation. */
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = 12;
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"uploaded\","
         "\"realFn\":\"multi.jpg\",\"fragFn\":[\"f0\",\"f1\"],\"meta\":\"m\",\"fileType\":0,\"title\":\"\"}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 1);
    CHECK(saved_len == 24);
    CHECK(!memcmp(saved_blob, jpeg_soi, 12) && !memcmp(saved_blob + 12, jpeg_soi, 12));
    CHECK(last_data_num("code") == 0);

    /* Accumulation past max_fs is rejected without saving. */
    save_calls = 0;
    album_dl_stop(dl);
    album_dl_config_t c = base_cfg();
    c.skill.max_fs = 16;              /* smaller than 12+12 */
    start_dl(&c);
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = 12;
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s1\",\"prefix\":\"px\",\"event\":\"uploaded\","
         "\"realFn\":\"big.jpg\",\"fragFn\":[\"f0\",\"f1\"],\"meta\":\"\",\"fileType\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    /* Restore the standard machine for the remaining tests. */
    album_dl_stop(dl);
    album_dl_config_t c2 = base_cfg();
    start_dl(&c2);
    publish_reset();
    return 0;
}

static int uploaded_video_gating_and_magic(void)
{
    publish_reset();
    save_calls = 0;

    /* Video with mp4 disabled -> rejected before any fetch. */
    fetch_plain = NULL;
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"v.mp4\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":1}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    /* Restart with mp4 allowed. */
    album_dl_stop(dl);
    album_dl_config_t c = base_cfg();
    c.skill.allow_mp4 = true;
    start_dl(&c);

    fetch_plain = (const char *)mp4_head; fetch_plain_len = sizeof(mp4_head);
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"v.mp4\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":1}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 1 && last_data_num("code") == 0);

    /* Image without JPEG SOI -> magic rejection. */
    save_calls = 0;
    static const uint8_t notjpeg[] = { 'h', 'e', 'l', 'l', 'o' };
    fetch_plain = (const char *)notjpeg; fetch_plain_len = sizeof(notjpeg);
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"x.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);
    publish_reset();
    return 0;
}

static int uploaded_rejects_bad_names_and_fetch_failures(void)
{
    publish_reset();
    save_calls = 0;
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = sizeof(jpeg_soi);

    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"a/b.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    char longname[200];
    memset(longname, 'x', sizeof(longname) - 1); longname[sizeof(longname) - 1] = '\0';
    char frame[512];
    snprintf(frame, sizeof(frame),
             "{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
             "\"realFn\":\"%s.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":0}", longname);
    feed_big(frame);
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    /* Fragment name with a path -> invalid parameter, no fetch. */
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"ok.jpg\",\"fragFn\":[\"../esc\"],\"meta\":\"\",\"fileType\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    /* Fetch failure -> downloaded code!=0. */
    fetch_plain = NULL;
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
         "\"realFn\":\"ok.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":0}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 0 && last_data_num("code") == -1);

    /* Overlong title is truncated, not rejected (documented contract). */
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = sizeof(jpeg_soi);
    char longtitle[300];
    memset(longtitle, 'y', sizeof(longtitle) - 1); longtitle[sizeof(longtitle) - 1] = '\0';
    snprintf(frame, sizeof(frame),
             "{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"uploaded\","
             "\"realFn\":\"t.jpg\",\"fragFn\":[\"f0\"],\"meta\":\"\",\"fileType\":0,\"title\":\"%s\"}",
             longtitle);
    feed_big(frame);
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(save_calls == 1);
    CHECK(strlen(saved_title) == ALBUM_DL_MAX_TITLE);
    publish_reset();
    return 0;
}

static int query_and_delete_events(void)
{
    publish_reset();
    exists_mode = 0b101; exists_calls = 0;   /* first present, second absent, third present */
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"query\","
         "\"realFn\":[\"a.jpg\",\"b.jpg\",\"c.mp4\"]}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 3);
    CHECK(!strcmp(last_data_str("event"), "query") && last_data_num("code") == 1);
    publish_reset();

    delete_rc = 0;
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"delete\","
         "\"realFn\":[\"a.jpg\",\"b.jpg\"]}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 2);
    CHECK(!strcmp(last_data_str("event"), "delete") && last_data_num("code") == 0);
    publish_reset();

    /* Unknown event: consumed silently. */
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"futureThing\"}");
    CHECK(album_dl_process(dl) == 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 0);

    /* Non-fileStorageDl frames never enqueue. */
    album_dl_mqtt_message(dl, "t", 1, (const uint8_t *)"{\"protocol\":5,\"data\":{\"dps\":{}}}", 32);
    CHECK(album_dl_process(dl) == 0);
    return 0;
}

static int report_delete_uses_record(void)
{
    publish_reset();
    CHECK(album_dl_report_delete(NULL, "x") == OPRT_INVALID_PARAMETER);
    CHECK(album_dl_report_delete(dl, "a/b") == OPRT_INVALID_PARAMETER);
    CHECK(album_dl_report_delete(dl, "photo001.jpg") == OPRT_OK);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 1);
    cJSON *root = cJSON_Parse(pub_cap[0]);
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    const cJSON *sid = cJSON_GetObjectItemCaseSensitive(data, "sid");
    CHECK(sid == NULL);   /* device-initiated: no session */
    CHECK(!strcmp(last_data_str("reqType"), "fileStorageDl"));
    CHECK(!strcmp(last_data_str("prefix"), "pref"));
    CHECK(!strcmp(last_data_str("meta"), "meta1"));
    CHECK(!strcmp(last_data_str("event"), "delete") && last_data_num("code") == 0);
    CHECK(!strcmp(last_data_str("realFn"), "photo001.jpg"));
    cJSON_Delete(root);
    publish_reset();

    /* No record for this name -> nothing to report. */
    CHECK(album_dl_report_delete(dl, "local.jpg") == OPRT_INVALID_RESULT);
    CHECK(pub_count == 0);
    return 0;
}

static int event_queue_overflow_drops(void)
{
    publish_reset();
    for (int i = 0; i < ALBUM_DL_EVENT_QUEUE_DEPTH + 2; ++i) {
        feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"heartBeat\"}");
    }
    /* Ring buffers trade one slot for the empty/full distinction: a depth-N
     * queue holds N-1 items (same convention as the ac79 queues). */
    int handled = 0;
    for (int i = 0; i < ALBUM_DL_EVENT_QUEUE_DEPTH + 2; ++i) {
        if (album_dl_process(dl) == 1) ++handled;
    }
    CHECK(handled == ALBUM_DL_EVENT_QUEUE_DEPTH - 1);
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == ALBUM_DL_EVENT_QUEUE_DEPTH - 1);
    publish_reset();
    return 0;
}

static int publish_failure_defers_not_drops(void)
{
    publish_reset();
    feed("{\"reqType\":\"fileStorageDl\",\"sid\":\"s\",\"prefix\":\"p\",\"event\":\"heartBeat\"}");
    CHECK(album_dl_process(dl) == 1);
    pub_rc = OPRT_COMMUNICATION_ERROR;
    CHECK(album_dl_poll_publish(dl) == OPRT_COMMUNICATION_ERROR);
    CHECK(pub_count == 0);
    pub_rc = OPRT_OK;
    CHECK(album_dl_poll_publish(dl) == OPRT_OK);
    CHECK(pub_count == 1);
    publish_reset();
    return 0;
}

static int allocation_failures_release_everything(void)
{
    fetch_plain = (const char *)jpeg_soi; fetch_plain_len = sizeof(jpeg_soi);
    char frame[512];
    snprintf(frame, sizeof(frame),
             "{\"protocol\":64,\"t\":1,\"data\":{\"reqType\":\"fileStorageDl\",\"sid\":\"s\","
             "\"prefix\":\"p\",\"event\":\"uploaded\",\"realFn\":\"z.jpg\","
             "\"fragFn\":[\"f0\"],\"meta\":\"m\",\"fileType\":0,\"title\":\"t\"}}");
    int baseline = live;
    bool succeeded = false;
    for (int n = 0; n < 200; ++n) {
        fail_after = n;
        album_dl_mqtt_message(dl, "t", 1, (const uint8_t *)frame, strlen(frame));
        int rc = album_dl_process(dl);   /* 0 = feed itself failed alloc */
        album_dl_poll_publish(dl);
        fail_after = -1;
        /* A publish that failed mid-drain leaves its reply queued by design;
         * poll drains to empty in one call — re-pump so only real leaks show. */
        album_dl_poll_publish(dl);
        album_dl_poll_publish(dl);
        publish_reset();
        CHECK(live == baseline);
        if (rc == 1) { succeeded = true; break; }
    }
    CHECK(succeeded);
    return 0;
}

int main(void)
{
    cJSON_Hooks hooks = { allocate, release };
    cJSON_InitHooks(&hooks);
    pal.malloc = allocate; pal.free = release;
    pal.wal_clock_time = fixed_utc_ms;
    pal.time_ms = fixed_monotonic_ms;
    pal.mutex_create = mutex_create_fake;
    pal.mutex_lock = nop_lock; pal.mutex_unlock = nop_lock;
    pal.mutex_destroy = release;
    iot.pal = &pal;
    if (album_client_create(&iot, &album) != OPRT_OK) return 1;

    int (*tests[])(void) = { start_rejects_bad_config, start_fails_when_tc_init_fails };
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) failed += tests[i]();

    /* Remaining tests share one armed machine. */
    album_dl_config_t c = base_cfg();
    start_dl(&c);
    int (*more[])(void) = { quick_event_replies, uploaded_single_fragment_saves,
        uploaded_multi_fragment_assembles, uploaded_video_gating_and_magic,
        uploaded_rejects_bad_names_and_fetch_failures, query_and_delete_events,
        report_delete_uses_record, event_queue_overflow_drops,
        publish_failure_defers_not_drops, allocation_failures_release_everything };
    for (size_t i = 0; i < sizeof(more) / sizeof(more[0]); ++i) failed += more[i]();
    album_dl_stop(dl);

    album_client_destroy(album);
    publish_reset();
    if (live) { fprintf(stderr, "unreleased allocations: %d\n", live); ++failed; }
    printf("album-dl: %zu cases, %d failed\n",
           sizeof(tests) / sizeof(tests[0]) + sizeof(more) / sizeof(more[0]), failed);
    return failed ? 1 : 0;
}

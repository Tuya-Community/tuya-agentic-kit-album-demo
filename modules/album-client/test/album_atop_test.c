/* album-client contract tests. The ATOP boundary is faked; the SDK generic
 * call's encryption/TLS/envelope behavior remains covered by
 * iot_atop_call_test. */
#include "album_client.h"
#include "iot_atop.h"
#include "cJSON.h"
#include "mbedtls/base64.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int calls, frees, live, fail_after = -1;
static int response_rc;
static const char *response_json;
static char api[128];
static const char *expect_version;
static cJSON *request_body;
static pal_t pal;
static iot_client_t iot;
static album_client_t *album;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #x); return 1; } } while (0)

static void *allocate(size_t n)
{
    if (fail_after == 0) return NULL;
    if (fail_after > 0) --fail_after;
    void *p = malloc(n);
    if (p) ++live;
    return p;
}
static void release(void *p) { if (p) { --live; free(p); } }
/* PAL contract (ADR 0003): wal_clock_time is mandatory. Fixed UTC above the
 * Nov-2023 sync floor so the "t" gate in album_call passes deterministically. */
static uint64_t fixed_utc_ms(void) { return 1700000001000ULL; }

int iot_atop_call(iot_client_t *client, const iot_atop_request_t *req,
                  iot_atop_response_t *out)
{
    (void)client;
    ++calls;
    memset(out, 0, sizeof(*out));
    snprintf(api, sizeof(api), "%s", req->api);
    if (strcmp(req->version, expect_version)) return OPRT_INVALID_PARAMETER;
    cJSON_Delete(request_body);
    request_body = cJSON_Parse(req->data);
    if (response_rc == OPRT_ATOP_BUSINESS_ERROR) {
        strcpy(out->error_code, "SING_VALIDATE_FALED");
        strcpy(out->error_msg, "signature rejected");
    }
    if (response_json) {
        out->result = allocate(strlen(response_json) + 1);
        if (!out->result) return OPRT_MALLOC_FAILED;
        strcpy(out->result, response_json);
    }
    return response_rc;
}
void iot_atop_response_free(iot_client_t *client, iot_atop_response_t *out)
{
    (void)client; ++frees; release(out->result); memset(out, 0, sizeof(*out));
}
static const char *str(const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(request_body, key);
    return cJSON_IsString(v) ? v->valuestring : "";
}
static int number(const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(request_body, key);
    return cJSON_IsNumber(v) ? (int)v->valueint : -1;
}
static void response(const char *json) { response_rc = OPRT_OK; response_json = json; }

/* The nested skill string, parsed. NULL when the body has no string skill. */
static cJSON *skill_json(void)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(request_body, "skill");
    return cJSON_IsString(v) ? cJSON_Parse(v->valuestring) : NULL;
}

static int lifecycle(void)
{
    album_client_t *out = (void *)1;
    CHECK(album_client_create(NULL, &out) == OPRT_INVALID_PARAMETER);
    CHECK(album_client_create(&iot, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(out == NULL);
    fail_after = 0;
    CHECK(album_client_create(&iot, &out) == OPRT_MALLOC_FAILED);
    fail_after = -1;
    CHECK(album_client_create(&iot, &out) == OPRT_OK);
    album_client_destroy(out);
    album_client_destroy(NULL);
    return 0;
}

static int tc_init_shape_and_tckey(void)
{
    unsigned char key[ALBUM_TC_KEY_LEN];
    for (int i = 0; i < ALBUM_TC_KEY_LEN; ++i) key[i] = (unsigned char)i;
    unsigned char encoded[32];
    size_t olen = 0;
    CHECK(mbedtls_base64_encode(encoded, sizeof(encoded), &olen, key, sizeof(key)) == 0);
    char json[96];
    snprintf(json, sizeof(json), "{\"tckey\":\"%s\"}", (const char *)encoded);

    album_skill_t skill = { .resolution = "480*320", .max_fs = 512u * 1024u, .max_fc = 300 };
    expect_version = "2.0";
    uint8_t tckey[ALBUM_TC_KEY_LEN];
    response(json);
    CHECK(album_atop_tc_init(album, &skill, tckey, NULL) == OPRT_OK);
    CHECK(!strcmp(api, "thing.tc.init"));
    CHECK(memcmp(tckey, key, sizeof(key)) == 0);

    cJSON *sk = skill_json();
    CHECK(sk != NULL);
    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(sk, "sdkVer");
    const cJSON *res = cJSON_GetObjectItemCaseSensitive(sk, "resolution");
    const cJSON *maxfs = cJSON_GetObjectItemCaseSensitive(sk, "maxFs");
    const cJSON *maxfc = cJSON_GetObjectItemCaseSensitive(sk, "maxFc");
    const cJSON *alg = cJSON_GetObjectItemCaseSensitive(sk, "checksumAlg");
    const cJSON *formats = cJSON_GetObjectItemCaseSensitive(sk, "allowFormats");
    CHECK(cJSON_IsString(ver) && !strcmp(ver->valuestring, "agentic-kit"));
    CHECK(cJSON_IsString(res) && !strcmp(res->valuestring, "480*320"));
    CHECK(cJSON_IsNumber(maxfs) && maxfs->valueint == 512 * 1024);
    CHECK(cJSON_IsNumber(maxfc) && maxfc->valueint == 300);
    CHECK(cJSON_IsString(alg) && !strcmp(alg->valuestring, "SHA-1"));
    CHECK(cJSON_IsArray(formats) && cJSON_GetArraySize(formats) == 2);
    cJSON_Delete(sk);

    /* t single-value rule: the body t is the PAL second the URL t repeats. */
    CHECK(number("t") == 1700000001);

    skill.allow_mp4 = true;
    response(json);
    CHECK(album_atop_tc_init(album, &skill, tckey, NULL) == OPRT_OK);
    sk = skill_json();
    CHECK(sk != NULL);
    formats = cJSON_GetObjectItemCaseSensitive(sk, "allowFormats");
    CHECK(cJSON_IsArray(formats) && cJSON_GetArraySize(formats) == 3);
    const cJSON *third = cJSON_GetArrayItem(formats, 2);
    CHECK(cJSON_IsString(third) && !strcmp(third->valuestring, "mp4"));
    cJSON_Delete(sk);
    return 0;
}

static int tc_init_rejects_malformed_results(void)
{
    album_skill_t skill = { .resolution = "480*320", .max_fs = 1, .max_fc = 1 };
    expect_version = "2.0";
    uint8_t tckey[ALBUM_TC_KEY_LEN];

    const char *bad[] = { NULL, "null", "{}", "false", "{\"tckey\":5}",
                          "{\"tckey\":\"YWJjZA==\"}",        /* 4 bytes, not 16 */
                          "{\"tckey\":\"!!!not-base64!!!\"}" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        response(bad[i]);
        CHECK(album_atop_tc_init(album, &skill, tckey, NULL) == OPRT_INVALID_RESULT);
    }

    response_rc = OPRT_ATOP_BUSINESS_ERROR; response_json = NULL;
    iot_atop_rejection_t rejection;
    CHECK(album_atop_tc_init(album, &skill, tckey, &rejection) == OPRT_ATOP_BUSINESS_ERROR);
    CHECK(!strcmp(rejection.code, "SING_VALIDATE_FALED"));
    CHECK(!strcmp(rejection.msg, "signature rejected"));
    return 0;
}

static uint64_t zero_ms(void) { return 0; }

static int utc_gate_refuses_to_sign(void)
{
    pal_t no_utc = pal;
    no_utc.wal_clock_time = zero_ms;
    iot_client_t client = iot;
    client.pal = &no_utc;
    album_client_t *ctx = NULL;
    CHECK(album_client_create(&client, &ctx) == OPRT_OK);
    album_skill_t skill = { .resolution = "480*320", .max_fs = 1, .max_fc = 1 };
    int before = calls;
    uint8_t tckey[ALBUM_TC_KEY_LEN];
    expect_version = "2.0";
    CHECK(album_atop_tc_init(ctx, &skill, tckey, NULL) == OPRT_UNINITIALIZED);
    CHECK(album_atop_storage_config_get(ctx, NULL, NULL) == OPRT_INVALID_PARAMETER);
    album_storage_config_t cfg;
    CHECK(album_atop_storage_config_get(ctx, &cfg, NULL) == OPRT_UNINITIALIZED);
    album_folder_page_t page;
    CHECK(album_atop_folder_item_page(ctx, "a1", 0, 10, &page, NULL) == OPRT_UNINITIALIZED);
    CHECK(calls == before);
    album_client_destroy(ctx);
    return 0;
}

static int invalid_arguments_do_not_call_cloud(void)
{
    int before = calls;
    album_skill_t skill = { .resolution = "480*320", .max_fs = 1, .max_fc = 1 };
    uint8_t tckey[ALBUM_TC_KEY_LEN];
    CHECK(album_atop_tc_init(NULL, &skill, tckey, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_tc_init(album, NULL, tckey, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_tc_init(album, &skill, NULL, NULL) == OPRT_INVALID_PARAMETER);
    album_skill_t bad = skill; bad.resolution = NULL;
    CHECK(album_atop_tc_init(album, &bad, tckey, NULL) == OPRT_INVALID_PARAMETER);
    bad = skill; bad.resolution = "";
    CHECK(album_atop_tc_init(album, &bad, tckey, NULL) == OPRT_INVALID_PARAMETER);
    bad = skill; bad.max_fs = 0;
    CHECK(album_atop_tc_init(album, &bad, tckey, NULL) == OPRT_INVALID_PARAMETER);
    bad = skill; bad.max_fc = 0;
    CHECK(album_atop_tc_init(album, &bad, tckey, NULL) == OPRT_INVALID_PARAMETER);

    CHECK(album_atop_storage_config_get(NULL, NULL, NULL) == OPRT_INVALID_PARAMETER);
    album_storage_config_t cfg;
    CHECK(album_atop_storage_config_get(album, NULL, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_storage_config_get(NULL, &cfg, NULL) == OPRT_INVALID_PARAMETER);

    album_folder_page_t page;
    CHECK(album_atop_folder_item_page(NULL, "a1", 0, 10, &page, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_folder_item_page(album, NULL, 0, 10, &page, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_folder_item_page(album, "", 0, 10, &page, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_folder_item_page(album, "a1", 0, 0, &page, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(album_atop_folder_item_page(album, "a1", 0, 10, NULL, NULL) == OPRT_INVALID_PARAMETER);
    CHECK(calls == before);
    return 0;
}

static const char *cfg_keys[8] = { "provider", "ak", "sk", "bucket", "endpoint", "token", "region", "path" };
static const char *cfg_vals[8] = { "COS", "ak-1", "", "b", "cos.ap-gz.myqcloud.com", "tok", "ap-guangzhou", "/p/2026" };

/* Rebuild the full config JSON minus key[skip]. */
static void config_json_minus(int skip, char *buf, size_t cap)
{
    size_t off = 0;
    off += (size_t)snprintf(buf + off, cap - off, "{");
    for (int j = 0; j < 8; ++j) {
        if (j == skip) continue;
        off += (size_t)snprintf(buf + off, cap - off, "%s\"%s\":\"%s\"",
                                (off > 1) ? "," : "", cfg_keys[j], cfg_vals[j]);
    }
    snprintf(buf + off, cap - off, "}");
}

static int storage_config_shape(void)
{
    expect_version = "2.0";
    album_storage_config_t cfg;
    char full[1024];
    config_json_minus(-1, full, sizeof(full));
    response(full);
    CHECK(album_atop_storage_config_get(album, &cfg, NULL) == OPRT_OK);
    CHECK(!strcmp(api, "thing.tc.config.get"));
    CHECK(number("action") == 1);
    CHECK(number("t") == 1700000001);
    CHECK(!strcmp(cfg.provider, "COS"));
    CHECK(!strcmp(cfg.sk, ""));            /* empty tolerated: some providers */
    CHECK(!strcmp(cfg.endpoint, "cos.ap-gz.myqcloud.com"));
    CHECK(!strcmp(cfg.path, "/p/2026"));

    /* Dropping any one field breaks the shape. */
    for (int i = 0; i < 8; ++i) {
        char missing[1024];
        config_json_minus(i, missing, sizeof(missing));
        response(missing);
        CHECK(album_atop_storage_config_get(album, &cfg, NULL) == OPRT_INVALID_RESULT);
    }

    /* provider decides the URL shape: empty is fatal. */
    response("{\"provider\":\"\",\"ak\":\"a\",\"sk\":\"s\",\"bucket\":\"b\",\"endpoint\":\"e\",\"token\":\"t\",\"region\":\"r\",\"path\":\"p\"}");
    CHECK(album_atop_storage_config_get(album, &cfg, NULL) == OPRT_INVALID_RESULT);

    /* Overlong values are never silently truncated. */
    char big[1024];
    snprintf(big, sizeof(big), "{\"provider\":\"COS\",\"ak\":\"%0130d\",\"sk\":\"s\",\"bucket\":\"b\",\"endpoint\":\"e\",\"token\":\"t\",\"region\":\"r\",\"path\":\"p\"}", 1);
    response(big);
    CHECK(album_atop_storage_config_get(album, &cfg, NULL) == OPRT_INVALID_RESULT);
    return 0;
}

static int folder_page_shape(void)
{
    expect_version = "1.0";
    response("{\"nextCursorId\":\"20\",\"totalCount\":35,\"albumName\":\"Trip\","
             "\"items\":[{\"realFn\":\"a.jpg\",\"fileType\":0},"
             "{\"objectKey\":\"path/deep/b.jpg\",\"fileType\":\"1\"}]}");
    album_folder_page_t page;
    CHECK(album_atop_folder_item_page(album, "album-9", 7, 10, &page, NULL) == OPRT_OK);
    CHECK(!strcmp(api, "thing.tc.album.folder.item.get"));
    CHECK(!strcmp(str("deviceId"), iot.devid));
    CHECK(number("cursorId") == 7 && number("pageSize") == 10);
    CHECK(!strcmp(str("albumId"), "album-9"));
    CHECK(number("t") == 1700000001);
    CHECK(page.next_cursor_id == 20);       /* numeric string accepted */
    CHECK(page.total_count == 35);
    CHECK(!strcmp(page.album_name, "Trip"));
    CHECK(page.count == 2);
    CHECK(!strcmp(page.items[0].name, "a.jpg") && page.items[0].file_type == 0);
    CHECK(!strcmp(page.items[1].name, "b.jpg") && page.items[1].file_type == 1);
    album_folder_page_free(album, &page);
    CHECK(page.items == NULL && page.count == 0);
    album_folder_page_free(album, &page);   /* double free is a no-op */
    return 0;
}

static int folder_page_last_page_and_drops(void)
{
    expect_version = "1.0";
    response("{\"totalCount\":2,\"items\":[{\"realFn\":\"a.jpg\"}]}");
    album_folder_page_t page;
    CHECK(album_atop_folder_item_page(album, "a", 10, 10, &page, NULL) == OPRT_OK);
    CHECK(page.next_cursor_id == 0);        /* absent = last page */
    CHECK(page.album_name[0] == '\0');      /* absent albumName tolerated */
    CHECK(page.count == 1 && page.items[0].file_type == -1);
    album_folder_page_free(album, &page);

    /* Names the album cannot store are dropped, not truncated. */
    char long_name[200];
    memset(long_name, 'x', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = '\0';
    char json[512];
    snprintf(json, sizeof(json),
             "{\"items\":[{\"realFn\":\"%s\"},{\"realFn\":\"\"},{\"fileType\":0},"
             "{\"objectKey\":\"only-dir/\"},{\"realFn\":\"ok.jpg\"}]}",
             long_name);
    response(json);
    CHECK(album_atop_folder_item_page(album, "a", 0, 10, &page, NULL) == OPRT_OK);
    CHECK(page.count == 1);
    CHECK(!strcmp(page.items[0].name, "ok.jpg"));
    album_folder_page_free(album, &page);

    response("{\"items\":[]}");
    CHECK(album_atop_folder_item_page(album, "a", 0, 10, &page, NULL) == OPRT_OK);
    CHECK(page.count == 0 && page.items == NULL);
    album_folder_page_free(album, &page);

    const char *bad[] = { NULL, "null", "{}", "{\"items\":{}}", "{\"items\":\"x\"}" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        response(bad[i]);
        CHECK(album_atop_folder_item_page(album, "a", 0, 10, &page, NULL) == OPRT_INVALID_RESULT);
        CHECK(page.items == NULL && page.count == 0);
    }
    return 0;
}

static int allocation_failures_release_everything(void)
{
    expect_version = "1.0";
    response("{\"nextCursorId\":2,\"totalCount\":1,\"albumName\":\"n\","
             "\"items\":[{\"realFn\":\"a.jpg\",\"fileType\":0}]}");
    cJSON_Delete(request_body); request_body = NULL;
    int baseline = live;
    bool succeeded = false;
    for (int n = 0; n < 60; ++n) {
        fail_after = n;
        album_folder_page_t page = {0};
        int rc = album_atop_folder_item_page(album, "a", 0, 10, &page, NULL);
        fail_after = -1;
        CHECK(rc == OPRT_OK || rc == OPRT_MALLOC_FAILED || rc == OPRT_INVALID_RESULT);
        album_folder_page_free(album, &page);
        cJSON_Delete(request_body); request_body = NULL;
        CHECK(live == baseline);
        if (rc == OPRT_OK) { succeeded = true; break; }
    }
    CHECK(succeeded);
    return 0;
}

int main(void)
{
    cJSON_Hooks hooks = { allocate, release };
    cJSON_InitHooks(&hooks);
    pal.malloc = allocate; pal.free = release; pal.wal_clock_time = fixed_utc_ms;
    strcpy(iot.devid, "dev123");
    iot.pal = &pal;
    if (album_client_create(&iot, &album) != OPRT_OK) return 1;
    int (*tests[])(void) = { lifecycle, tc_init_shape_and_tckey,
        tc_init_rejects_malformed_results, utc_gate_refuses_to_sign,
        invalid_arguments_do_not_call_cloud, storage_config_shape,
        folder_page_shape, folder_page_last_page_and_drops,
        allocation_failures_release_everything };
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) failed += tests[i]();
    cJSON_Delete(request_body);
    album_client_destroy(album);
    if (calls != frees) { fprintf(stderr, "calls %d != frees %d\n", calls, frees); ++failed; }
    if (live) { fprintf(stderr, "unreleased allocations: %d\n", live); ++failed; }
    printf("album-client: %zu cases, %d failed\n", sizeof(tests) / sizeof(tests[0]), failed);
    return failed ? 1 : 0;
}

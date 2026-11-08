/**
 * @file album_atop.c
 * @brief thing.tc.* ATOP wrappers: tc channel registration (tckey),
 *        object-storage credentials, cloud album folder manifest pages.
 */

#include "album_internal.h"
#include "log.h"

#include "mbedtls/base64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Interface versions: tc.init / config.get are real-device verified (see
 * CONTEXT.md). The folder manifest version is assumed — one macro to fix if
 * the cloud rejects it. */
#define ALBUM_ATOP_VER_TC       "2.0"
#define ALBUM_ATOP_VER_STORAGE  "2.0"
#define ALBUM_ATOP_VER_FOLDER   "1.0"

/* Same fail-closed floor as biz_call: a PAL reporting no UTC cannot sign. */
#define ALBUM_UTC_FLOOR_MS 1700000000000ULL

int album_call(album_client_t *ctx, const char *api, const char *version,
               cJSON *body, cJSON **result, iot_atop_rejection_t *rejection)
{
    *result = NULL;
    if (!body) return OPRT_MALLOC_FAILED;
    /* Cloud timestamps come from PAL UTC (ADR 0003; 0 = unavailable), not
     * libc time. The tc service re-signs with the body "t" and the URL "t":
     * they must carry the same second. The URL t is re-read inside
     * iot_atop_call; reading here immediately before keeps both reads in the
     * same second except on a boundary straddle, which surfaces as a cloud
     * signature rejection for the caller to retry. */
    uint64_t utc_ms = ctx->pal->wal_clock_time();
    if (utc_ms < ALBUM_UTC_FLOOR_MS) {
        log_tag_warn("album", "PAL reports UTC unavailable; refusing signed %s request", api);
        cJSON_Delete(body);
        return OPRT_UNINITIALIZED;
    }
    if (!cJSON_AddNumberToObject(body, "t", (double)(utc_ms / 1000U))) {
        cJSON_Delete(body);
        return OPRT_MALLOC_FAILED;
    }
    char *text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!text) return OPRT_MALLOC_FAILED;

    iot_atop_request_t request = { .api = api, .version = version, .data = text };
    iot_atop_response_t response = {0};
    int rc = iot_atop_call(ctx->iot, &request, &response);
    cJSON_free(text);
    if (rc == OPRT_ATOP_BUSINESS_ERROR && rejection) {
        snprintf(rejection->code, sizeof(rejection->code), "%s", response.error_code);
        snprintf(rejection->msg, sizeof(rejection->msg), "%s", response.error_msg);
    }
    if (rc == OPRT_OK) {
        if (response.result) *result = cJSON_ParseWithOpts(response.result, NULL, 1);
        if (!*result || cJSON_IsNull(*result) || cJSON_IsFalse(*result)) {
            cJSON_Delete(*result);
            *result = NULL;
            rc = OPRT_INVALID_RESULT;
        }
    }
    iot_atop_response_free(ctx->iot, &response);
    if (rc != OPRT_OK) log_tag_warn("album", "%s failed: %d", api, rc);
    return rc;
}

/* Field must be present and a string fitting `cap`; may be empty unless
 * `required`. Never silently truncated. */
static int copy_string(const cJSON *obj, const char *key, char *out, size_t cap, bool required)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    out[0] = '\0';
    if (!v || cJSON_IsNull(v)) return required ? OPRT_INVALID_RESULT : OPRT_OK;
    if (!cJSON_IsString(v) || strlen(v->valuestring) >= cap) return OPRT_INVALID_RESULT;
    strcpy(out, v->valuestring);
    return (required && !out[0]) ? OPRT_INVALID_RESULT : OPRT_OK;
}

int album_atop_tc_init(album_client_t *client, const album_skill_t *skill,
                       uint8_t tckey[ALBUM_TC_KEY_LEN],
                       iot_atop_rejection_t *rejection)
{
    if (!client || !skill || !tckey) return OPRT_INVALID_PARAMETER;
    if (!skill->resolution || !skill->resolution[0] || skill->max_fs == 0 || skill->max_fc == 0) {
        return OPRT_INVALID_PARAMETER;
    }

    /* skill is a JSON *string* nested in the body, not an object. */
    cJSON *inner = cJSON_CreateObject();
    if (!inner) return OPRT_MALLOC_FAILED;
    cJSON *formats = cJSON_AddArrayToObject(inner, "allowFormats");
    const char *fmt[3] = { "jpg", "jpeg", skill->allow_mp4 ? "mp4" : NULL };
    bool ok = formats != NULL &&
              cJSON_AddStringToObject(inner, "sdkVer",
                                      (skill->sdk_ver && skill->sdk_ver[0]) ? skill->sdk_ver : "agentic-kit") != NULL &&
              cJSON_AddStringToObject(inner, "resolution", skill->resolution) != NULL &&
              cJSON_AddNumberToObject(inner, "maxFs", (double)skill->max_fs) != NULL &&
              cJSON_AddNumberToObject(inner, "maxFc", (double)skill->max_fc) != NULL &&
              cJSON_AddStringToObject(inner, "checksumAlg", "SHA-1") != NULL;
    for (int i = 0; ok && i < 3; ++i) {
        if (!fmt[i]) break;
        cJSON *entry = cJSON_CreateString(fmt[i]);
        if (!entry || !cJSON_AddItemToArray(formats, entry)) ok = false;
    }
    if (!ok) {
        cJSON_Delete(inner);
        return OPRT_MALLOC_FAILED;
    }
    char *skill_text = cJSON_PrintUnformatted(inner);
    cJSON_Delete(inner);
    if (!skill_text) return OPRT_MALLOC_FAILED;

    cJSON *body = cJSON_CreateObject();
    if (!body) {
        cJSON_free(skill_text);
        return OPRT_MALLOC_FAILED;
    }
    if (!cJSON_AddStringToObject(body, "skill", skill_text)) {
        cJSON_free(skill_text);
        cJSON_Delete(body);
        return OPRT_MALLOC_FAILED;
    }
    cJSON_free(skill_text);

    cJSON *result = NULL;
    int rc = album_call(client, "thing.tc.init", ALBUM_ATOP_VER_TC, body, &result, rejection);
    if (rc != OPRT_OK) return rc;

    char encoded[64];
    rc = copy_string(result, "tckey", encoded, sizeof(encoded), true);
    cJSON_Delete(result);
    if (rc != OPRT_OK) return rc;

    size_t decoded = 0;
    if (mbedtls_base64_decode(tckey, ALBUM_TC_KEY_LEN, &decoded,
                              (const unsigned char *)encoded, strlen(encoded)) != 0 ||
        decoded != ALBUM_TC_KEY_LEN) {
        log_tag_warn("album", "thing.tc.init returned a malformed tckey");
        return OPRT_INVALID_RESULT;
    }
    return OPRT_OK;
}

/* All storage fields must be present and fit — the cloud always sends the
 * full set (verified in the ac79 port); a missing one means a malformed
 * result, and values are never silently truncated. Only provider must be
 * nonempty: it decides the URL/auth shape. */
static int copy_storage_field(const cJSON *obj, const char *key, char *out, size_t cap)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!v || !cJSON_IsString(v) || strlen(v->valuestring) >= cap) {
        return OPRT_INVALID_RESULT;
    }
    strcpy(out, v->valuestring);
    if (!out[0] && !strcmp(key, "provider")) return OPRT_INVALID_RESULT;
    return OPRT_OK;
}

int album_atop_storage_config_get(album_client_t *client,
                                  album_storage_config_t *out,
                                  iot_atop_rejection_t *rejection)
{
    if (!client || !out) return OPRT_INVALID_PARAMETER;

    cJSON *body = cJSON_CreateObject();
    if (!body) return OPRT_MALLOC_FAILED;
    if (!cJSON_AddNumberToObject(body, "action", 1)) {
        cJSON_Delete(body);
        return OPRT_MALLOC_FAILED;
    }

    cJSON *result = NULL;
    int rc = album_call(client, "thing.tc.config.get", ALBUM_ATOP_VER_STORAGE,
                        body, &result, rejection);
    if (rc != OPRT_OK) return rc;

    rc = copy_storage_field(result, "provider", out->provider, sizeof(out->provider));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "ak", out->ak, sizeof(out->ak));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "sk", out->sk, sizeof(out->sk));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "bucket", out->bucket, sizeof(out->bucket));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "endpoint", out->endpoint, sizeof(out->endpoint));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "token", out->token, sizeof(out->token));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "region", out->region, sizeof(out->region));
    if (rc == OPRT_OK) rc = copy_storage_field(result, "path", out->path, sizeof(out->path));
    cJSON_Delete(result);
    return rc;
}

/* nextCursorId: number or numeric string; 0/absent/empty = last page. */
static uint32_t parse_cursor(const cJSON *obj)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, "nextCursorId");
    if (cJSON_IsNumber(v)) return (uint32_t)v->valueint;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        return (uint32_t)strtoul(v->valuestring, NULL, 10);
    }
    return 0;
}

/* fileType: number or numeric string; absent stays -1. */
static int parse_file_type(const cJSON *obj)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, "fileType");
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        return atoi(v->valuestring);
    }
    return -1;
}

int album_atop_folder_item_page(album_client_t *client, const char *album_id,
                                uint32_t cursor_id, uint32_t page_size,
                                album_folder_page_t *out,
                                iot_atop_rejection_t *rejection)
{
    if (!client || !album_id || !album_id[0] || !out || page_size == 0) {
        return OPRT_INVALID_PARAMETER;
    }
    memset(out, 0, sizeof(*out));

    cJSON *body = cJSON_CreateObject();
    if (!body) return OPRT_MALLOC_FAILED;
    if (!cJSON_AddStringToObject(body, "deviceId", client->iot->devid) ||
        !cJSON_AddNumberToObject(body, "cursorId", (double)cursor_id) ||
        !cJSON_AddNumberToObject(body, "pageSize", (double)page_size) ||
        !cJSON_AddStringToObject(body, "albumId", album_id)) {
        cJSON_Delete(body);
        return OPRT_MALLOC_FAILED;
    }

    cJSON *result = NULL;
    int rc = album_call(client, "thing.tc.album.folder.item.get",
                        ALBUM_ATOP_VER_FOLDER, body, &result, rejection);
    if (rc != OPRT_OK) return rc;

    out->next_cursor_id = parse_cursor(result);
    const cJSON *total = cJSON_GetObjectItemCaseSensitive(result, "totalCount");
    if (cJSON_IsNumber(total)) out->total_count = (uint32_t)total->valueint;
    rc = copy_string(result, "albumName", out->album_name, sizeof(out->album_name), false);

    const cJSON *items = cJSON_GetObjectItemCaseSensitive(result, "items");
    if (rc == OPRT_OK) {
        if (!cJSON_IsArray(items)) rc = OPRT_INVALID_RESULT;
    }
    if (rc == OPRT_OK) {
        int n = cJSON_GetArraySize(items);
        if (n > 0) {
            out->items = (album_item_t *)client->pal->malloc((size_t)n * sizeof(album_item_t));
            if (!out->items) rc = OPRT_MALLOC_FAILED;
        }
    }
    if (rc == OPRT_OK) {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, items) {
            const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "realFn");
            const char *chosen = (cJSON_IsString(name) && name->valuestring) ? name->valuestring : NULL;
            if (!chosen) {
                const cJSON *key = cJSON_GetObjectItemCaseSensitive(item, "objectKey");
                if (cJSON_IsString(key) && key->valuestring) {
                    chosen = key->valuestring;
                    const char *slash = strrchr(chosen, '/');
                    if (slash) chosen = slash + 1;
                }
            }
            /* No name at all, or longer than the local cap: drop the entry.
             * A name the album cannot store on disk is unusable either way. */
            if (!chosen || strlen(chosen) == 0 || strlen(chosen) > ALBUM_ITEM_NAME_MAX) continue;
            strcpy(out->items[out->count].name, chosen);
            out->items[out->count].file_type = parse_file_type(item);
            out->count++;
        }
    }
    cJSON_Delete(result);
    if (rc != OPRT_OK) album_folder_page_free(client, out);
    return rc;
}

void album_folder_page_free(album_client_t *client, album_folder_page_t *page)
{
    if (!client || !page) return;
    if (page->items) client->pal->free(page->items);
    memset(page, 0, sizeof(*page));
}

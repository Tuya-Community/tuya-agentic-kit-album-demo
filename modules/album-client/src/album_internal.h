#ifndef ALBUM_INTERNAL_H
#define ALBUM_INTERNAL_H

#include "album_client.h"
#include "iot_atop.h"
#include "cJSON.h"

struct album_client {
    iot_client_t *iot;
    const pal_t  *pal;
};

/* Same fail-closed floor as biz_call: a PAL reporting no UTC cannot sign. */
#define ALBUM_UTC_FLOOR_MS 1700000000000ULL

/* Shared call plumbing: stamps the PAL-UTC "t" onto `body`, calls
 * iot_atop_call with the given interface version, parses "result" with
 * require-result semantics and propagates rejections. Consumes `body` on
 * every path; owns nothing in `*result` on failure. */
int album_call(album_client_t *ctx, const char *api, const char *version,
               cJSON *body, cJSON **result, iot_atop_rejection_t *rejection);

/* --- album_storage_dl.c, exposed for the contract tests (no I/O) --- */

/* Epoch seconds -> UTC six-tuple. Dependency-free (no newlib gmtime_r), so
 * every port signs the same x-amz-date for the same epoch. */
int album_dl_epoch_to_utc(uint32_t epoch, int *Y, int *M, int *D,
                          int *h, int *mi, int *sec);

/* provider -> (host, uri). COS/S3: host bucket.endpoint, uri path/frag;
 * Azure: host ak+endpoint, uri bucket path/frag + SAS token tail.
 * Unsupported provider -> OPRT_NOT_SUPPORTED. */
int album_dl_build_request(const album_storage_config_t *cfg, const char *frag,
                           char *host, size_t hcap, char *uri, size_t ucap);

/* COS q-sign (HMAC-SHA1) and S3 AWS4 (HMAC-SHA256, UNSIGNED-PAYLOAD with
 * session token), both bound to `now_epoch` for deterministic tests. */
int album_dl_cos_authorization(const album_storage_config_t *cfg, uint32_t now_epoch,
                               const char *uri, char *auth, size_t cap);
int album_dl_s3_signature(const album_storage_config_t *cfg, uint32_t now_epoch,
                          const char *uri, char *date, size_t dcap,
                          char *auth, size_t acap);

/* Parse a complete HTTP response already in buf[0..used): status, header
 * end, Content-Length; then strip the 64-byte header and AES-128-CBC decrypt
 * the body in place with tckey, verifying and removing PKCS7 padding.
 * On success *plain points into buf. Mutates buf. */
int album_dl_parse_http_decrypt(uint8_t *buf, size_t used,
                                const uint8_t tckey[ALBUM_TC_KEY_LEN],
                                uint8_t **plain, size_t *plain_len);
#endif

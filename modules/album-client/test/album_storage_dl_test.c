/* album-client fragment download contract tests — no I/O. The crypto path
 * is checked with known-answer signatures (independently computed with
 * Python's hmac/hashlib) and an mbedtls-mirrored encrypt/decrypt round trip;
 * the TLS transport itself stays covered by P6 device bring-up. */
#include "album_internal.h"
#include "iot_atop.h"
#include "mbedtls/aes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int live, fail_after = -1;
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
static uint64_t fixed_utc_ms(void) { return 1700000000000ULL; }
static uint64_t fixed_monotonic_ms(void) { return 123456ULL; }
static uint64_t zero_ms(void) { return 0; }

int iot_atop_call(iot_client_t *c, const iot_atop_request_t *r, iot_atop_response_t *o)
{ (void)c; (void)r; (void)o; return OPRT_COMMUNICATION_ERROR; }
void iot_atop_response_free(iot_client_t *c, iot_atop_response_t *o) { (void)c; (void)o; }

static int epoch_to_utc_known_dates(void)
{
    int Y, M, D, h, mi, s;
    CHECK(album_dl_epoch_to_utc(0, &Y, &M, &D, &h, &mi, &s) == OPRT_OK);
    CHECK(Y == 1970 && M == 1 && D == 1 && h == 0 && mi == 0 && s == 0);
    CHECK(album_dl_epoch_to_utc(1700000000, &Y, &M, &D, &h, &mi, &s) == OPRT_OK);
    CHECK(Y == 2023 && M == 11 && D == 14 && h == 22 && mi == 13 && s == 20);
    /* Leap-day boundary: 2000-02-29 00:00:00 UTC. */
    CHECK(album_dl_epoch_to_utc(951782400, &Y, &M, &D, &h, &mi, &s) == OPRT_OK);
    CHECK(Y == 2000 && M == 2 && D == 29 && h == 0 && mi == 0 && s == 0);
    /* 2024-02-29 23:59:59 UTC (most recent leap day). */
    CHECK(album_dl_epoch_to_utc(1709251199, &Y, &M, &D, &h, &mi, &s) == OPRT_OK);
    CHECK(Y == 2024 && M == 2 && D == 29 && h == 23 && mi == 59 && s == 59);
    CHECK(album_dl_epoch_to_utc(0, NULL, &M, &D, &h, &mi, &s) == OPRT_INVALID_PARAMETER);
    return 0;
}

static int build_request_shapes(void)
{
    album_storage_config_t cfg;
    char host[320], uri[1408];

    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.provider, "COS");
    strcpy(cfg.ak, "ak"); strcpy(cfg.sk, "sk");
    strcpy(cfg.bucket, "bkt"); strcpy(cfg.endpoint, "cos.ap-gz.myqcloud.com");
    strcpy(cfg.token, "tok"); strcpy(cfg.region, "ap-guangzhou");
    strcpy(cfg.path, "/p/2026");
    CHECK(album_dl_build_request(&cfg, "f0", host, sizeof(host), uri, sizeof(uri)) == OPRT_OK);
    CHECK(!strcmp(host, "bkt.cos.ap-gz.myqcloud.com"));
    CHECK(!strcmp(uri, "/p/2026/f0"));

    strcpy(cfg.provider, "s3");
    CHECK(album_dl_build_request(&cfg, "frag-9", host, sizeof(host), uri, sizeof(uri)) == OPRT_OK);
    CHECK(!strcmp(host, "bkt.cos.ap-gz.myqcloud.com"));
    CHECK(!strcmp(uri, "/p/2026/frag-9"));

    strcpy(cfg.provider, "AZURE");
    strcpy(cfg.ak, "account");
    strcpy(cfg.endpoint, ".blob.core.windows.net");
    strcpy(cfg.bucket, "container");
    strcpy(cfg.token, "?sv=2022-11-02&sig=abc");
    strcpy(cfg.path, "/shots");
    CHECK(album_dl_build_request(&cfg, "f0", host, sizeof(host), uri, sizeof(uri)) == OPRT_OK);
    CHECK(!strcmp(host, "account.blob.core.windows.net"));
    CHECK(!strcmp(uri, "container/shots/f0?sv=2022-11-02&sig=abc"));

    /* OSS/GCS URL shapes are documented but signing is unverified: refuse. */
    strcpy(cfg.provider, "OSS");
    CHECK(album_dl_build_request(&cfg, "f0", host, sizeof(host), uri, sizeof(uri)) == OPRT_NOT_SUPPORTED);
    strcpy(cfg.provider, "GCS");
    CHECK(album_dl_build_request(&cfg, "f0", host, sizeof(host), uri, sizeof(uri)) == OPRT_NOT_SUPPORTED);

    strcpy(cfg.provider, "COS");
    CHECK(album_dl_build_request(&cfg, "", host, sizeof(host), uri, sizeof(uri)) == OPRT_INVALID_PARAMETER);
    CHECK(album_dl_build_request(&cfg, "a/b", host, sizeof(host), uri, sizeof(uri)) == OPRT_OK); /* build is name-agnostic; entry validates */
    CHECK(album_dl_build_request(&cfg, "f0", host, 8, uri, sizeof(uri)) == OPRT_INVALID_RESULT);
    CHECK(album_dl_build_request(&cfg, "f0", host, sizeof(host), uri, 8) == OPRT_INVALID_RESULT);
    return 0;
}

static int cos_authorization_known_answer(void)
{
    album_storage_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.provider, "COS");
    strcpy(cfg.ak, "ak1"); strcpy(cfg.sk, "c2VjcmV0");
    char auth[1400];
    CHECK(album_dl_cos_authorization(&cfg, 1700000000u, "/p/2026/f0",
                                     auth, sizeof(auth)) == OPRT_OK);
    /* Independently computed with Python hmac/hashlib over the same inputs. */
    CHECK(!strcmp(auth,
        "q-sign-algorithm=sha1&q-ak=ak1&q-sign-time=1700000000;1700000300"
        "&q-key-time=1700000000;1700000300&q-header-list=&q-url-param-list="
        "&q-signature=49139254cd647192f716471aa5a69b86c1005266"));
    /* Different uri changes the signature. */
    CHECK(album_dl_cos_authorization(&cfg, 1700000000u, "/p/2026/f1",
                                     auth, sizeof(auth)) == OPRT_OK);
    CHECK(!strstr(auth, "49139254cd647192f716471aa5a69b86c1005266"));
    /* Tiny buffer is rejected, not truncated. */
    CHECK(album_dl_cos_authorization(&cfg, 1700000000u, "/p/2026/f0", auth, 32) != OPRT_OK);
    return 0;
}

static int s3_signature_known_answer(void)
{
    album_storage_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.provider, "S3");
    strcpy(cfg.ak, "AKIA1"); strcpy(cfg.sk, "wJalrXUtnFEMI");
    strcpy(cfg.bucket, "mybucket"); strcpy(cfg.endpoint, "s3.amazonaws.com");
    strcpy(cfg.token, "tok123"); strcpy(cfg.region, "us-east-1");
    char date[40], auth[1400];
    CHECK(album_dl_s3_signature(&cfg, 1700000000u, "/p/2026/f0",
                                date, sizeof(date), auth, sizeof(auth)) == OPRT_OK);
    CHECK(!strcmp(date, "20231114T221320Z"));
    /* Independently computed with Python hmac/hashlib (AWS4 derivation). */
    CHECK(!strcmp(auth,
        "AWS4-HMAC-SHA256 Credential=AKIA1/20231114/us-east-1/s3/aws4_request,"
        "SignedHeaders=host;x-amz-content-sha256;x-amz-date;x-amz-security-token,"
        "Signature=e57c1f7e52af3c97a96b81c44dd8541c678eeb9256884c6e83031daed6a2099f"));
    return 0;
}

/* Mirror-encrypt a fragment with mbedtls, then run it through the parser. */
static size_t build_response(const uint8_t *key, const uint8_t *iv,
                             const uint8_t *plain, size_t plain_len,
                             uint8_t *out, size_t cap)
{
    size_t pad = 16 - (plain_len % 16);
    size_t padded = plain_len + pad;
    unsigned char enc[512];
    memcpy(enc, plain, plain_len);
    for (size_t i = 0; i < pad; ++i) enc[plain_len + i] = (unsigned char)pad;

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_enc(&aes, key, 128);
    unsigned char iv_copy[16];
    memcpy(iv_copy, iv, 16);
    mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, padded, iv_copy, enc, enc);
    mbedtls_aes_free(&aes);

    /* 64B header: ver[4] + iv[16] + reserved[44] */
    uint8_t header[64];
    memset(header, 0, sizeof(header));
    header[0] = 1;
    memcpy(header + 4, iv, 16);

    int n = snprintf((char *)out, cap, "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n",
                     (size_t)(64 + padded));
    memcpy(out + n, header, 64);
    memcpy(out + n + 64, enc, padded);
    return (size_t)n + 64 + padded;
}

static int parse_http_decrypt_round_trip(void)
{
    uint8_t key[16], iv[16];
    for (int i = 0; i < 16; ++i) { key[i] = (uint8_t)i; iv[i] = (uint8_t)(0x10 + i); }
    uint8_t plain[100];
    for (size_t i = 0; i < sizeof(plain); ++i) plain[i] = (uint8_t)(i * 7);

    static uint8_t buf[1024];
    size_t used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    uint8_t *out = NULL; size_t out_len = 0;
    CHECK(album_dl_parse_http_decrypt(buf, used, key, &out, &out_len) == OPRT_OK);
    CHECK(out == buf + ALBUM_DL_HEADER_LEN);
    CHECK(out_len == sizeof(plain));
    CHECK(memcmp(out, plain, out_len) == 0);

    /* Exact-block plaintext: full 16-byte pad block, still 96 out. */
    uint8_t p96[96];
    for (size_t i = 0; i < sizeof(p96); ++i) p96[i] = (uint8_t)(i ^ 0xA5);
    used = build_response(key, iv, p96, sizeof(p96), buf, sizeof(buf));
    CHECK(album_dl_parse_http_decrypt(buf, used, key, &out, &out_len) == OPRT_OK);
    CHECK(out_len == 96 && memcmp(out, p96, 96) == 0);
    return 0;
}

static int parse_http_decrypt_failures(void)
{
    uint8_t key[16], iv[16], wrong[16];
    for (int i = 0; i < 16; ++i) {
        key[i] = (uint8_t)i; iv[i] = (uint8_t)(0x10 + i); wrong[i] = 0xEE;
    }
    uint8_t plain[70];
    for (size_t i = 0; i < sizeof(plain); ++i) plain[i] = (uint8_t)(i * 3);
    static uint8_t buf[1024];
    uint8_t *out = NULL; size_t out_len = 0;

    /* Wrong key: CBC garbage fails the PKCS7 check. */
    size_t used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    CHECK(album_dl_parse_http_decrypt(buf, used, wrong, &out, &out_len) == OPRT_COMMUNICATION_ERROR);
    CHECK(out == NULL && out_len == 0);

    /* HTTP failure status. */
    used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    memcpy(buf, "HTTP/1.1 403 Forbidden", 22);
    CHECK(album_dl_parse_http_decrypt(buf, used, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    /* Truncated against Content-Length. */
    used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    CHECK(album_dl_parse_http_decrypt(buf, used - 5, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    /* No HTTP header end at all. */
    memset(buf, 'x', 128);
    CHECK(album_dl_parse_http_decrypt(buf, 128, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    /* Body shorter than header + one block, or not 16-aligned (handcrafted so
     * Content-Length agrees and the alignment check is what fires). */
    memcpy(buf, "HTTP/1.1 200 OK\r\nContent-Length: 65\r\n\r\n", 39);
    memset(buf + 39, 7, 65);
    CHECK(album_dl_parse_http_decrypt(buf, 39 + 65, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);
    memcpy(buf, "HTTP/1.1 200 OK\r\nContent-Length: 70\r\n\r\n", 39);
    memset(buf + 39, 7, 70);
    CHECK(album_dl_parse_http_decrypt(buf, 39 + 70, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    /* Corrupted padding byte. */
    used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    buf[used - 1] ^= 0xFF;
    CHECK(album_dl_parse_http_decrypt(buf, used, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    /* Length lying: claimed pad run does not match the ciphertext tail. */
    used = build_response(key, iv, plain, sizeof(plain), buf, sizeof(buf));
    buf[used - 1] = 16; buf[used - 2] = 16;
    CHECK(album_dl_parse_http_decrypt(buf, used, key, &out, &out_len) == OPRT_COMMUNICATION_ERROR);

    CHECK(album_dl_parse_http_decrypt(NULL, used, key, &out, &out_len) == OPRT_INVALID_PARAMETER);
    return 0;
}

static int download_entry_rejects_without_network(void)
{
    album_storage_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    strcpy(cfg.provider, "COS");
    strcpy(cfg.ak, "a"); strcpy(cfg.sk, "s");
    strcpy(cfg.bucket, "b"); strcpy(cfg.endpoint, "e");
    strcpy(cfg.token, "t"); strcpy(cfg.region, "r"); strcpy(cfg.path, "p");
    uint8_t key[16] = {0};
    static uint8_t buf[512];
    uint8_t *out = NULL; size_t out_len = 0;

    CHECK(album_storage_download_fragment(NULL, &cfg, key, "f0", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, NULL, key, "f0", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, NULL, "f0", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, NULL, buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, "a/b", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, "../x", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, "..x", buf, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, "f0", NULL, sizeof(buf), &out, &out_len) == OPRT_INVALID_PARAMETER);
    CHECK(album_storage_download_fragment(album, &cfg, key, "f0", buf, sizeof(buf), NULL, &out_len) == OPRT_INVALID_PARAMETER);

    /* Unverified provider fails closed before any socket is opened. */
    strcpy(cfg.provider, "OSS");
    CHECK(album_storage_download_fragment(album, &cfg, key, "f0", buf, sizeof(buf), &out, &out_len) == OPRT_NOT_SUPPORTED);
    CHECK(out == NULL && out_len == 0);

    /* PAL UTC unavailable: refuse to sign, again without network. */
    strcpy(cfg.provider, "COS");
    pal_t dead = pal;
    dead.wal_clock_time = zero_ms;
    iot_client_t client = iot;
    client.pal = &dead;
    album_client_t *ctx = NULL;
    CHECK(album_client_create(&client, &ctx) == OPRT_OK);
    CHECK(album_storage_download_fragment(ctx, &cfg, key, "f0", buf, sizeof(buf), &out, &out_len) == OPRT_UNINITIALIZED);
    album_client_destroy(ctx);
    return 0;
}

static int buffer_size_math(void)
{
    CHECK(album_dl_buffer_size(512u * 1024u) == 512u * 1024u + ALBUM_DL_HEADER_LEN + 16u + 1024u);
    CHECK(album_dl_buffer_size(0) == ALBUM_DL_HEADER_LEN + 16u + 1024u);
    return 0;
}

int main(void)
{
    cJSON_Hooks hooks = { allocate, release };
    cJSON_InitHooks(&hooks);
    pal.malloc = allocate; pal.free = release;
    pal.wal_clock_time = fixed_utc_ms;
    pal.time_ms = fixed_monotonic_ms;
    iot.pal = &pal;
    if (album_client_create(&iot, &album) != OPRT_OK) return 1;
    int (*tests[])(void) = { epoch_to_utc_known_dates, build_request_shapes,
        cos_authorization_known_answer, s3_signature_known_answer,
        parse_http_decrypt_round_trip, parse_http_decrypt_failures,
        download_entry_rejects_without_network, buffer_size_math };
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) failed += tests[i]();
    album_client_destroy(album);
    if (live) { fprintf(stderr, "unreleased allocations: %d\n", live); ++failed; }
    printf("album-storage-dl: %zu cases, %d failed\n", sizeof(tests) / sizeof(tests[0]), failed);
    return failed ? 1 : 0;
}

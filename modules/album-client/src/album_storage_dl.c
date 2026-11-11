/**
 * @file album_storage_dl.c
 * @brief One encrypted fragment: object-storage HTTPS GET (COS / S3 / Azure)
 *        + tckey AES-128-CBC decryption.
 *
 * Wire spec carried over from the real-device-verified tuya-agentic-ac79
 * port (see CONTEXT.md "Wire facts"). Provider coverage matches it too:
 * COS, S3 and Azure only — OSS/GCS URL shapes are documented but their
 * signing is not verified, so they fail closed with OPRT_NOT_SUPPORTED
 * until someone can align them against the real cloud.
 */

#include "album_internal.h"
#include "log.h"
#include "tls.h"

#include "mbedtls/aes.h"
#include "mbedtls/md.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read-loop budgets, from the ac79 port (relaxed once for link jitter). */
#define ALBUM_DL_TIMEOUT_MS        25000u
#define ALBUM_DL_READ_SLICE_MS     3000u
#define ALBUM_DL_TLS_CONNECT_MS    15000u
#define ALBUM_DL_WRITE_MS          10000u

#define ALBUM_DL_HOST_CAP          320
#define ALBUM_DL_URI_CAP           1408
#define ALBUM_DL_AUTH_CAP          1400
#define ALBUM_DL_DATE_CAP          40
#define ALBUM_DL_REQ_CAP           4608

size_t album_dl_buffer_size(uint32_t max_fragment_bytes)
{
    /* 64B header + one extra CBC block (padding) + HTTP response head. */
    return (size_t)max_fragment_bytes + ALBUM_DL_HEADER_LEN + 16u + 1024u;
}

static void hex_encode(const unsigned char *src, size_t len, char *dst)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[i * 2]     = hex[src[i] >> 4];
        dst[i * 2 + 1] = hex[src[i] & 15];
    }
    dst[len * 2] = '\0';
}

int album_dl_epoch_to_utc(uint32_t epoch, int *Y, int *M, int *D,
                          int *h, int *mi, int *sec)
{
    if (!Y || !M || !D || !h || !mi || !sec) return OPRT_INVALID_PARAMETER;
    uint32_t days = epoch / 86400u;
    uint32_t rem  = epoch % 86400u;
    *h   = (int)(rem / 3600u);
    *mi  = (int)((rem % 3600u) / 60u);
    *sec = (int)(rem % 60u);

    /* civil_from_days (Howard Hinnant): no libc time dependency. */
    int z   = (int)days + 719468;
    int era = z / 146097;
    int doe = z - era * 146097;                                  /* [0,146096] */
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int y   = yoe + era * 400;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);           /* [0,365] */
    int mp  = (5 * doy + 2) / 153;                               /* [0,11] */
    int d   = doy - (153 * mp + 2) / 5 + 1;                      /* [1,31] */
    int m   = (mp < 10) ? (mp + 3) : (mp - 9);                   /* [1,12] */
    if (m <= 2) y++;
    *Y = y; *M = m; *D = d;
    return OPRT_OK;
}

int album_dl_build_request(const album_storage_config_t *cfg, const char *frag,
                           char *host, size_t hcap, char *uri, size_t ucap)
{
    if (!cfg || !frag || !frag[0] || !host || !uri) return OPRT_INVALID_PARAMETER;
    int n;
    if (!strcmp(cfg->provider, "COS") || !strcmp(cfg->provider, "cos") ||
        !strcmp(cfg->provider, "S3")  || !strcmp(cfg->provider, "s3")) {
        n = snprintf(host, hcap, "%s.%s", cfg->bucket, cfg->endpoint);
        if (n < 0 || (size_t)n >= hcap) return OPRT_INVALID_RESULT;
        n = snprintf(uri, ucap, "%s/%s", cfg->path, frag);
    } else if (!strcmp(cfg->provider, "AZURE") || !strcmp(cfg->provider, "azure") ||
               !strcmp(cfg->provider, "AzureBlob")) {
        n = snprintf(host, hcap, "%s%s", cfg->ak, cfg->endpoint);
        if (n < 0 || (size_t)n >= hcap) return OPRT_INVALID_RESULT;
        /* SAS token ("?sv=...") rides as the URI query string. */
        n = snprintf(uri, ucap, "%s%s/%s%s", cfg->bucket, cfg->path, frag, cfg->token);
    } else {
        return OPRT_NOT_SUPPORTED;
    }
    return (n > 0 && (size_t)n < ucap) ? OPRT_OK : OPRT_INVALID_RESULT;
}

int album_dl_cos_authorization(const album_storage_config_t *cfg, uint32_t now_epoch,
                               const char *uri, char *auth, size_t cap)
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    if (!md || !cfg || !uri || !auth) return OPRT_INVALID_PARAMETER;

    char times[64], to_sign[512];
    snprintf(times, sizeof(times), "%u;%u", now_epoch, now_epoch + 300u);
    unsigned char sign_key[20], hash[20], sig[20];
    char sign_key_hex[41], hash_hex[41], sig_hex[41];
    int n = snprintf(to_sign, sizeof(to_sign), "get\n%s\n\n\n", uri);
    if (n < 0 || (size_t)n >= sizeof(to_sign)) return OPRT_INVALID_RESULT;
    if (mbedtls_md_hmac(md, (const unsigned char *)cfg->sk, strlen(cfg->sk),
                        (const unsigned char *)times, strlen(times), sign_key)) {
        return OPRT_COMMUNICATION_ERROR;
    }
    hex_encode(sign_key, 20, sign_key_hex);
    if (mbedtls_md(md, (const unsigned char *)to_sign, strlen(to_sign), hash)) {
        return OPRT_COMMUNICATION_ERROR;
    }
    hex_encode(hash, 20, hash_hex);
    n = snprintf(to_sign, sizeof(to_sign), "sha1\n%s\n%s\n", times, hash_hex);
    if (n < 0 || (size_t)n >= sizeof(to_sign)) return OPRT_INVALID_RESULT;
    if (mbedtls_md_hmac(md, (const unsigned char *)sign_key_hex, 40,
                        (const unsigned char *)to_sign, strlen(to_sign), sig)) {
        return OPRT_COMMUNICATION_ERROR;
    }
    hex_encode(sig, 20, sig_hex);
    n = snprintf(auth, cap,
                 "q-sign-algorithm=sha1&q-ak=%s&q-sign-time=%s&q-key-time=%s"
                 "&q-header-list=&q-url-param-list=&q-signature=%s",
                 cfg->ak, times, times, sig_hex);
    return (n > 0 && (size_t)n < cap) ? OPRT_OK : OPRT_INVALID_RESULT;
}

int album_dl_s3_signature(const album_storage_config_t *cfg, uint32_t now_epoch,
                          const char *uri, char *date, size_t dcap,
                          char *auth, size_t acap)
{
    if (!cfg || !uri || !date || !auth) return OPRT_INVALID_PARAMETER;
    int Y, Mo, D, h, Mi, S;
    if (album_dl_epoch_to_utc(now_epoch, &Y, &Mo, &D, &h, &Mi, &S) != OPRT_OK) {
        return OPRT_INVALID_PARAMETER;
    }
    snprintf(date, dcap, "%04d%02d%02dT%02d%02d%02dZ", Y, Mo, D, h, Mi, S);
    char day[9];
    memcpy(day, date, 8);
    day[8] = '\0';

    char canonical_headers[1600], canonical[2400], string_to_sign[512];
    snprintf(canonical_headers, sizeof(canonical_headers),
             "host:%s.%s\nx-amz-content-sha256:UNSIGNED-PAYLOAD\nx-amz-date:%s\n"
             "x-amz-security-token:%s\n",
             cfg->bucket, cfg->endpoint, date, cfg->token);
    snprintf(canonical, sizeof(canonical),
             "GET\n%s\n\n%s\nhost;x-amz-content-sha256;x-amz-date;x-amz-security-token\n"
             "UNSIGNED-PAYLOAD",
             uri, canonical_headers);

    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) return OPRT_INVALID_PARAMETER;
    unsigned char hash[32], key[32], k1[32], k2[32], k3[32], k4[32];
    char hash_hex[65];
    if (mbedtls_md(md, (const unsigned char *)canonical, strlen(canonical), hash)) {
        return OPRT_COMMUNICATION_ERROR;
    }
    hex_encode(hash, 32, hash_hex);
    snprintf(string_to_sign, sizeof(string_to_sign),
             "AWS4-HMAC-SHA256\n%s\n%s/%s/s3/aws4_request\n%s",
             date, day, cfg->region, hash_hex);
    char secret[160];
    snprintf(secret, sizeof(secret), "AWS4%s", cfg->sk);
    if (mbedtls_md_hmac(md, (const unsigned char *)secret, strlen(secret),
                        (const unsigned char *)day, 8, k1) ||
        mbedtls_md_hmac(md, k1, 32, (const unsigned char *)cfg->region,
                        strlen(cfg->region), k2) ||
        mbedtls_md_hmac(md, k2, 32, (const unsigned char *)"s3", 2, k3) ||
        mbedtls_md_hmac(md, k3, 32, (const unsigned char *)"aws4_request", 12, k4) ||
        mbedtls_md_hmac(md, k4, 32, (const unsigned char *)string_to_sign,
                        strlen(string_to_sign), key)) {
        return OPRT_COMMUNICATION_ERROR;
    }
    char sig[65];
    hex_encode(key, 32, sig);
    int n = snprintf(auth, acap,
                     "AWS4-HMAC-SHA256 Credential=%s/%s/%s/s3/aws4_request,"
                     "SignedHeaders=host;x-amz-content-sha256;x-amz-date;x-amz-security-token,"
                     "Signature=%s",
                     cfg->ak, day, cfg->region, sig);
    return (n > 0 && (size_t)n < acap) ? OPRT_OK : OPRT_INVALID_RESULT;
}

/* Find "\r\n\r\n" in [from, to); -1 when absent. */
static int find_header_end(const uint8_t *buf, int from, size_t to)
{
    if ((size_t)from + 4 > to) return -1;
    for (int i = from; i + 3 < (int)to; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return i;
        }
    }
    return -1;
}

int album_dl_parse_http_decrypt(uint8_t *buf, size_t used,
                                const uint8_t tckey[ALBUM_TC_KEY_LEN],
                                uint8_t **plain, size_t *plain_len)
{
    if (!buf || !tckey || !plain || !plain_len) return OPRT_INVALID_PARAMETER;
    *plain = NULL;
    *plain_len = 0;

    int hdr_end = find_header_end(buf, 0, used);
    if (hdr_end < 0) {
        log_tag_warn("album", "fragment response has no HTTP header end");
        return OPRT_COMMUNICATION_ERROR;
    }
    if (used < 12 || memcmp(buf, "HTTP/1.", 7)) {
        log_tag_warn("album", "fragment response: bad status line");
        return OPRT_COMMUNICATION_ERROR;
    }
    int status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
    if (status != 200 && status != 201) {
        log_tag_warn("album", "fragment GET returned HTTP %d", status);
        return OPRT_COMMUNICATION_ERROR;
    }

    /* Content-Length, both spellings; without it the peer close bounded the
     * read loop and the body is whatever landed. */
    size_t body_off = (size_t)hdr_end + 4;
    size_t body_len = used - body_off;
    int have_cl = 0;
    size_t cl = 0;
    for (int i = 0; i < hdr_end; i++) {
        const char *p = (const char *)buf + i;
        if (hdr_end - i > 15 &&
            (!memcmp(p, "content-length:", 15) || !memcmp(p, "Content-Length:", 15))) {
            int j = i + 15;
            while (j < hdr_end && (buf[j] == ' ' || buf[j] == '\t')) j++;
            while (j < hdr_end && buf[j] >= '0' && buf[j] <= '9') {
                cl = cl * 10u + (size_t)(buf[j] - '0');
                j++;
            }
            have_cl = 1;
            break;
        }
    }
    if (have_cl && body_len != cl) {
        log_tag_warn("album", "fragment body truncated: %u of %u bytes",
                     (unsigned)body_len, (unsigned)cl);
        return OPRT_COMMUNICATION_ERROR;
    }
    memmove(buf, buf + body_off, body_len);

    /* [64B header: ver[4]+iv[16]+reserved[44]][AES-128-CBC body, 16-aligned]. */
    if (body_len < ALBUM_DL_HEADER_LEN + 16 ||
        ((body_len - ALBUM_DL_HEADER_LEN) % 16) != 0) {
        log_tag_warn("album", "invalid encrypted fragment length %u", (unsigned)body_len);
        return OPRT_COMMUNICATION_ERROR;
    }
    uint8_t iv[16];
    memcpy(iv, buf + 4, 16);
    size_t cipher_len = body_len - ALBUM_DL_HEADER_LEN;

    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int arc = mbedtls_aes_setkey_dec(&aes, tckey, 128);
    if (!arc) {
        arc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, cipher_len,
                                    iv, buf + ALBUM_DL_HEADER_LEN, buf + ALBUM_DL_HEADER_LEN);
    }
    mbedtls_aes_free(&aes);
    if (arc) {
        log_tag_warn("album", "fragment AES-CBC decrypt failed: %d", arc);
        return OPRT_COMMUNICATION_ERROR;
    }

    uint8_t pad = buf[body_len - 1];
    bool pad_ok = (pad > 0 && pad <= 16 && pad <= cipher_len);
    for (size_t i = 0; pad_ok && i < pad; i++) {
        if (buf[body_len - 1 - i] != pad) pad_ok = false;
    }
    if (!pad_ok) {
        log_tag_warn("album", "fragment PKCS7 padding invalid");
        return OPRT_COMMUNICATION_ERROR;
    }

    *plain = buf + ALBUM_DL_HEADER_LEN;
    *plain_len = cipher_len - pad;
    return OPRT_OK;
}

static int valid_frag_name(const char *frag)
{
    return frag && frag[0] && !strchr(frag, '/') && !strstr(frag, "..");
}

int album_storage_download_fragment(album_client_t *client,
                                    const album_storage_config_t *cfg,
                                    const uint8_t tckey[ALBUM_TC_KEY_LEN],
                                    const char *frag_fn,
                                    uint8_t *buf, size_t buf_cap,
                                    uint8_t **plain, size_t *plain_len)
{
    if (!client || !cfg || !tckey || !valid_frag_name(frag_fn) ||
        !buf || !plain || !plain_len) {
        return OPRT_INVALID_PARAMETER;
    }
    *plain = NULL;
    *plain_len = 0;

    char host[ALBUM_DL_HOST_CAP], uri[ALBUM_DL_URI_CAP];
    int rc = album_dl_build_request(cfg, frag_fn, host, sizeof(host), uri, sizeof(uri));
    if (rc != OPRT_OK) {
        log_tag_warn("album", "fragment request build failed (provider=%s)", cfg->provider);
        return rc;
    }

    /* Off-stack: embedded callers may run this on small thread stacks. */
    char *req = (char *)client->pal->malloc(ALBUM_DL_REQ_CAP);
    if (!req) return OPRT_MALLOC_FAILED;

    char auth[ALBUM_DL_AUTH_CAP], date[ALBUM_DL_DATE_CAP];
    tls_t *tls = NULL;
    size_t used = 0;
    uint64_t t_start = client->pal->time_ms();
    uint64_t t_tls0 = 0, t_after_tls = 0, t_after_write = 0;
    uint64_t t_first = 0, t_loop_end = 0, t_dec0 = 0, t_after_dec = 0;
    do {
        int hn = snprintf(req, ALBUM_DL_REQ_CAP, "GET %s HTTP/1.1\r\nHost: %s\r\n",
                          uri, host);
        if (hn < 0 || hn >= ALBUM_DL_REQ_CAP) { rc = OPRT_INVALID_RESULT; break; }

        /* Object-storage signatures need real UTC — same fail-closed floor
         * as album_call; a garbage clock would sign garbage. */
        uint64_t utc_ms = client->pal->wal_clock_time();
        if (utc_ms < ALBUM_UTC_FLOOR_MS) {
            log_tag_warn("album", "PAL reports UTC unavailable; refusing to sign storage GET");
            rc = OPRT_UNINITIALIZED;
            break;
        }
        uint32_t now = (uint32_t)(utc_ms / 1000u);
        if (!strcmp(cfg->provider, "COS") || !strcmp(cfg->provider, "cos")) {
            rc = album_dl_cos_authorization(cfg, now, uri, auth, sizeof(auth));
            if (rc != OPRT_OK) break;
            hn += snprintf(req + hn, ALBUM_DL_REQ_CAP - hn,
                           "Authorization: %s\r\nx-cos-security-token: %s\r\n",
                           auth, cfg->token);
        } else if (!strcmp(cfg->provider, "S3") || !strcmp(cfg->provider, "s3")) {
            rc = album_dl_s3_signature(cfg, now, uri, date, sizeof(date), auth, sizeof(auth));
            if (rc != OPRT_OK) break;
            hn += snprintf(req + hn, ALBUM_DL_REQ_CAP - hn,
                           "x-amz-content-sha256: UNSIGNED-PAYLOAD\r\n"
                           "Authorization: %s\r\nx-amz-date: %s\r\n"
                           "x-amz-security-token: %s\r\n",
                           auth, date, cfg->token);
        } else {   /* Azure: SAS in URI, blob headers here */
            const char *sv = strstr(cfg->token, "sv=");
            if (!sv) { rc = OPRT_INVALID_RESULT; break; }
            char version[40];
            size_t i = 0;
            sv += 3;
            while (sv[i] && sv[i] != '&' && i < sizeof(version) - 1) {
                version[i] = sv[i];
                i++;
            }
            version[i] = '\0';
            hn += snprintf(req + hn, ALBUM_DL_REQ_CAP - hn,
                           "x-ms-blob-type: BlockBlob\r\nx-ms-version: %s\r\n", version);
        }
        if (hn < 0 || hn >= ALBUM_DL_REQ_CAP) { rc = OPRT_INVALID_RESULT; break; }
        hn += snprintf(req + hn, ALBUM_DL_REQ_CAP - hn, "Connection: close\r\n\r\n");
        if (hn < 0 || hn >= ALBUM_DL_REQ_CAP) { rc = OPRT_INVALID_RESULT; break; }

        tls_config_t tcfg = {
            .host              = host,
            .port              = 443,
            .sni               = host,
            /* ac79 parity: object storage has no device-side CA bundle; the
             * tckey carries fragment confidentiality. Server-auth hardening
             * (cacert/bundle) is a pending cross-cutting change. */
            .verify            = TLS_VERIFY_NONE,
            .force_tls12       = true,
            .ciphersuites      = tls_ciphersuites_tuya_default(),
            .connect_timeout_ms = ALBUM_DL_TLS_CONNECT_MS,
            .pal               = client->pal,
        };
        t_tls0 = client->pal->time_ms();
        tls = tls_connect(&tcfg);
        t_after_tls = client->pal->time_ms();
        if (!tls) {
            log_tag_warn("album", "fragment TLS connect to %s failed", host);
            rc = OPRT_TLS_HANDSHAKE_FAILED;
            break;
        }
        if (tls_write(tls, (const uint8_t *)req, (size_t)hn, ALBUM_DL_WRITE_MS) != TLS_OK) {
            log_tag_warn("album", "fragment request write failed");
            rc = OPRT_COMMUNICATION_ERROR;
            break;
        }
        t_after_write = client->pal->time_ms();

        int peer_closed = 0;
        uint64_t t0 = client->pal->time_ms();
        for (;;) {
            if (client->pal->time_ms() - t0 > ALBUM_DL_TIMEOUT_MS) {
                log_tag_warn("album", "fragment download timeout (%u bytes)", (unsigned)used);
                break;
            }
            size_t space = buf_cap - used;
            if (!space) {
                log_tag_warn("album", "fragment exceeds working buffer");
                break;
            }
            int n = tls_read(tls, buf + used, space, ALBUM_DL_READ_SLICE_MS);
            if (n > 0) {
                if (!t_first) t_first = client->pal->time_ms();
                used += (size_t)n;
                continue;
            }
            if (n == 0) { peer_closed = 1; break; }
            if (n == TLS_ERR_AGAIN) continue;
            log_tag_warn("album", "fragment tls read error %d", n);
            break;
        }
        /* Connection: close means a well-behaved server ends the body with
         * the TCP/TLS close; parse_http_decrypt still cross-checks
         * Content-Length against what landed. */
        (void)peer_closed;
        t_loop_end = client->pal->time_ms();

        t_dec0 = client->pal->time_ms();
        rc = album_dl_parse_http_decrypt(buf, used, tckey, plain, plain_len);
        t_after_dec = client->pal->time_ms();
    } while (0);

    if (tls) tls_close(tls);
    client->pal->free(req);

    unsigned tls_ms  = (unsigned)(t_after_tls - t_tls0);
    unsigned ttfb_ms = (unsigned)(t_first ? t_first - t_after_write : 0);
    unsigned body_ms = (unsigned)((t_first && t_loop_end) ? t_loop_end - t_first : 0);
    unsigned bps     = body_ms ? (unsigned)((uint64_t)used * 1000u / body_ms) : 0u;
    unsigned dec_ms  = (unsigned)(t_after_dec - t_dec0);
    log_tag_info("album",
                 "frag '%s': tls=%ums ttfb=%ums xfer=%uB/%ums (%uKB/s) aes=%ums total=%ums rc=%d",
                 frag_fn, tls_ms, ttfb_ms, (unsigned)used, body_ms, bps / 1024u,
                 dec_ms, (unsigned)(client->pal->time_ms() - t_start), rc);
    return rc;
}

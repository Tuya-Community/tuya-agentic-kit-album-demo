#ifndef ALBUM_CLIENT_H
#define ALBUM_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "iot_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Cloud photo album services over the IoT Client's public ATOP generic call:
 * the Tuya "tc" file-push channel (`thing.tc.*`). This layer is protocol
 * only — no MQTT loop, no storage, no timers, no retries. The app owns
 * scheduling and serializes calls with client teardown. Call
 * iot_init()/iot_init_default() first; the IoT client and its PAL are
 * borrowed and must outlive this context and every result it allocates.
 *
 * Wire facts pinned in modules/album-client/CONTEXT.md; the short version:
 * - `thing.tc.init` / `thing.tc.config.get` are interface version "2.0"
 *   (real-device verified in the tuya-agentic-ac79 port).
 * - `thing.tc.album.folder.item.get` is "1.0" — assumed, pending real-device
 *   alignment; fix one macro if the cloud rejects it.
 */

typedef struct album_client album_client_t;

/** Create a context borrowing one activated IoT client. */
int album_client_create(iot_client_t *iot, album_client_t **out);
void album_client_destroy(album_client_t *client);

/* =========================================================================
 * thing.tc.init (v2.0) — register the file-push channel, fetch the tckey
 * ========================================================================= */

/** AES-128 key length in bytes; the tckey arrives base64-encoded. */
#define ALBUM_TC_KEY_LEN 16

typedef struct {
    const char *sdk_ver;    /* NULL/"" -> "agentic-kit" */
    const char *resolution; /* "W*H", e.g. "480*320" (required) */
    uint32_t    max_fs;     /* per-file byte cap the cloud enforces */
    uint32_t    max_fc;     /* album capacity in files */
    bool        allow_mp4;  /* allowFormats = jpg,jpeg plus mp4 when true */
} album_skill_t;

/**
 * @brief Register the tc channel and decode the per-device tckey.
 *
 * The key is idempotent server-side: repeated calls return the same key
 * (rebinding can lag with a signature rejection — the caller retries).
 * `tckey` receives the 16 decoded bytes; nothing is persisted here.
 */
int album_atop_tc_init(album_client_t *client, const album_skill_t *skill,
                       uint8_t tckey[ALBUM_TC_KEY_LEN],
                       iot_atop_rejection_t *rejection);

/* =========================================================================
 * thing.tc.config.get (v2.0) — object-storage credentials
 * ========================================================================= */

/** Field capacities mirror the wire contract (see CONTEXT.md). */
typedef struct {
    char provider[16];   /* "COS"/"S3"/"AZURE"/... decides URL + auth shape */
    char ak[128];
    char sk[128];
    char bucket[128];
    char endpoint[192];
    char token[768];     /* STS / SAS token; fragment-scoped, refetch per file */
    char region[64];
    char path[192];
} album_storage_config_t;

/**
 * @brief Fetch storage credentials (body `{"action":1}`).
 *
 * Credentials are short-lived; fetch fresh for every file, not once per
 * session.
 */
int album_atop_storage_config_get(album_client_t *client,
                                  album_storage_config_t *out,
                                  iot_atop_rejection_t *rejection);

/* =========================================================================
 * thing.tc.album.folder.item.get — cloud album folder manifest, one page
 * ========================================================================= */

/** Local file-name cap; longer names are dropped from the page. */
#define ALBUM_ITEM_NAME_MAX 64

typedef struct {
    char name[ALBUM_ITEM_NAME_MAX + 1];
    int  file_type;      /* 0 = image, 1 = video; -1 when the page omits it */
} album_item_t;

typedef struct {
    uint32_t      next_cursor_id; /* 0 = last page */
    uint32_t      total_count;
    char          album_name[64]; /* "" when the page omits it */
    album_item_t *items;          /* PAL-owned, `count` entries */
    uint32_t      count;          /* excludes dropped (>64-char) names */
} album_folder_page_t;

/**
 * @brief Fetch one manifest page (names only — photos themselves are local).
 *
 * Body carries the borrowed IoT client's devid as deviceId. `next_cursor_id`
 * accepts both number and numeric-string forms; 0/absent/empty = last page.
 * Item names prefer realFn, falling back to the objectKey basename.
 */
int album_atop_folder_item_page(album_client_t *client, const char *album_id,
                                uint32_t cursor_id, uint32_t page_size,
                                album_folder_page_t *out,
                                iot_atop_rejection_t *rejection);

/** Release a page's items. Safe on an already-empty page. */
void album_folder_page_free(album_client_t *client, album_folder_page_t *page);

/* =========================================================================
 * Fragment download + decryption (object storage -> plaintext)
 * ========================================================================= */

/** Encrypted-fragment wire layout: [header][AES-128-CBC body]. */
#define ALBUM_DL_HEADER_LEN 64

/** Working-buffer requirement for a fragment up to `max_fragment_bytes`
 *  plaintext: header + CBC block alignment + HTTP response head. */
size_t album_dl_buffer_size(uint32_t max_fragment_bytes);

/**
 * @brief Download one fragment over HTTPS and decrypt it with the tckey.
 *
 * `frag_fn` is the cloud fragment object name (leaf name only: no '/', no
 * ".."). `buf` is a caller-owned working buffer of at least
 * album_dl_buffer_size(maxFs) bytes; on success `*plain` points INTO `buf`
 * (do not free it separately) and holds `*plain_len` plaintext bytes — the
 * HTTP head has been stripped and PKCS7 padding removed.
 *
 * Transport follows the verified tuya-agentic-ac79 profile: TLS 1.2 with the
 * Tuya ciphersuite list and no peer verification (fragments carry their own
 * tckey confidentiality; server-auth hardening is a separate, pending
 * change). No application-layer retry: any failure fails the fragment.
 */
int album_storage_download_fragment(album_client_t *client,
                                    const album_storage_config_t *cfg,
                                    const uint8_t tckey[ALBUM_TC_KEY_LEN],
                                    const char *frag_fn,
                                    uint8_t *buf, size_t buf_cap,
                                    uint8_t **plain, size_t *plain_len);

/* =========================================================================
 * fileStorageDl event machine (MQTT protocol 64 down, protocol 65 up)
 * ========================================================================= */

/* Wire limits (see CONTEXT.md); title truncation is the documented cloud
 * contract for this one field. Queue depths are ring sizes: a depth-N queue
 * holds N-1 items (one slot trades for the empty/full distinction). */
#define ALBUM_DL_MAX_TITLE          128
#define ALBUM_DL_MAX_PREFIX_WIRE    16   /* doc: prefix <= 16 bytes */
#define ALBUM_DL_MAX_META_WIRE      64   /* doc: meta <= 64 bytes */
#define ALBUM_DL_EVENT_QUEUE_DEPTH  4
#define ALBUM_DL_REPLY_QUEUE_DEPTH  32

/** Fragment fetch seam. Same contract as album_storage_download_fragment;
 *  NULL = the real download. Injectable for offline tests. */
typedef int (*album_fetch_fn)(void *ud, const album_storage_config_t *cfg,
                              const uint8_t tckey[ALBUM_TC_KEY_LEN],
                              const char *frag_fn, uint8_t *buf, size_t buf_cap,
                              uint8_t **plain, size_t *plain_len);

typedef struct {
    album_skill_t skill;        /* capability set registered via tc.init */
    uint8_t      *dl_buf;       /* fragment working buffer,
                                   >= album_dl_buffer_size(skill.max_fs) */
    size_t        dl_buf_cap;

    /* Storage boundary: protocol -> app-owned album store. Required. */
    int  (*store_save)(void *ud, const char *realFn, const uint8_t *data,
                       size_t len, const char *prefix, const char *meta,
                       const char *title);          /* 0 = saved */
    int  (*store_delete)(void *ud, const char *realFn); /* 0 = deleted */
    int  (*store_exists)(void *ud, const char *realFn); /* 1 = present else 0 */
    /* Supplies the {prefix, meta} record a cloud-pushed file was saved with
     * (device-initiated delete reports echo them). NULL = no records. */
    int  (*store_get_record)(void *ud, const char *realFn,
                             char *prefix, size_t prefix_cap,
                             char *meta, size_t meta_cap); /* 0 = found */

    album_fetch_fn fetch_fragment;  /* NULL = real download */
    void          *ud;
} album_dl_config_t;

typedef struct album_dl_ctx album_dl_ctx_t;

/**
 * @brief Register the tc channel (one tc.init attempt — the caller owns
 *        retry policy) and arm the event machine.
 *
 * Copies `cfg` by value; the buffer and callbacks stay caller-owned and must
 * outlive the context. Fails (without leaving a context behind) when tc.init
 * fails or the storage callbacks are missing.
 */
int  album_dl_start(album_client_t *client, const album_dl_config_t *cfg,
                    album_dl_ctx_t **out);
void album_dl_stop(album_dl_ctx_t *ctx);

/** MQTT-thread hook (from iot_client's message_callback): filters
 *  protocol-64 fileStorageDl frames and enqueues them; everything else is
 *  ignored. Never blocks on the network. */
void album_dl_mqtt_message(album_dl_ctx_t *ctx, const char *topic,
                           size_t topic_len, const uint8_t *data,
                           size_t data_len);

/** Worker hook: handle at most ONE pending event (downloads may block for
 *  seconds). Returns 1 when an event was handled, 0 when idle, <0 on
 *  internal errors (the event is still consumed). Poll with pal->sleep_ms
 *  when idle. */
int album_dl_process(album_dl_ctx_t *ctx);

/** Main-thread hook: pump queued replies through iot_client_publish().
 *  Returns the first publish error (reply kept at the queue head for the
 *  next pump); 0 when drained or nothing to do. */
int album_dl_poll_publish(album_dl_ctx_t *ctx);

/** Device-initiated delete report for a cloud-pushed file. Needs the
 *  {prefix, meta} record from store_get_record; files without one (local
 *  or AI-generated) have nothing to report. */
int album_dl_report_delete(album_dl_ctx_t *ctx, const char *realFn);

#ifdef __cplusplus
}
#endif
#endif

/**
 * @file album_demo_main.c
 * @brief Entry point for the PC photo album demo, with QR provisioning.
 *
 * Three ways in:
 *   ./album_demo                          pair with the built-in test
 *                                         authorization code (QR in the
 *                                         terminal, scan with the app),
 *                                         or reuse saved credentials
 *   ./album_demo --pair                   force re-pairing (drops saved
 *                                         credentials first)
 *   ./album_demo <devid> <secret_key> <local_key> [album_dir]
 *                                         run with activated credentials
 *
 * Activation stores devid/secret_key/local_key/schema_id in
 * album_creds.json (and the product schema in album_schema.json), so the
 * second run skips pairing and boots straight into the frame.
 */

#include "album_app.h"
#include "album_log.h"
#include "album_ui.h"
#include "cJSON.h"
#include "iot_client.h"
#include "log.h"
#include "qrcodegen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Test authorization codes for the photo-frame product (platform-issued,
 * same committed-defaults pattern as the scan-by-app demo). */
#define DEFAULT_UUID        "uuid8d3faf02d8b795c0"
#define DEFAULT_AUTHKEY     "ASIUMe5rtKQdm0X4wt0OxY6uBdUdAZdp"
#define DEFAULT_PRODUCT_KEY "lf20djvss2mwrwcj"

#define CREDS_FILE  "album_creds.json"
#define CREDS_BAK   "album_creds.bak.json"
#define SCHEMA_FILE "album_schema.json"

/* -- tiny credential store ------------------------------------------------- */

static int creds_save(const iot_client_t *client)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddStringToObject(root, "devid", client->devid);
    cJSON_AddStringToObject(root, "secret_key", client->secret_key);
    cJSON_AddStringToObject(root, "local_key", client->local_key);
    cJSON_AddStringToObject(root, "schema_id", client->schema_id);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return -1;

    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%s.tmp", CREDS_FILE);
    FILE *f = fopen(tmp, "w");
    int ok = -1;
    if (f) {
        ok = (fputs(text, f) != EOF) ? 0 : -1;
        fclose(f);
        if (rename(tmp, CREDS_FILE) != 0) {
            remove(CREDS_FILE);
            ok = rename(tmp, CREDS_FILE);
        }
    }
    cJSON_free(text);
    return ok;
}

static int creds_load(const char *path, char *devid, char *secret, char *local, char *schema_id)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char buf[8192];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) return -1;
    const cJSON *v;
    const char *fields[] = { "devid", "secret_key", "local_key", "schema_id" };
    char *dsts[] = { devid, secret, local, schema_id };
    int ok = 0;
    for (int i = 0; i < 4; ++i) {
        v = cJSON_GetObjectItemCaseSensitive(root, fields[i]);
        if (!cJSON_IsString(v) || !v->valuestring[0]) { ok = -1; break; }
        strcpy(dsts[i], v->valuestring);
    }
    cJSON_Delete(root);
    return ok;
}

/* -- pairing phase state (read by the UI thread, written by main) ----------- */

enum { PHASE_RUN = 0, PHASE_PAIRING, PHASE_PAIR_FAILED, PHASE_RESETTING };
static volatile int g_phase = PHASE_PAIRING;
static char g_qr_url[300];

/* -- QR pairing (scan-by-app pattern) -------------------------------------- */

static void print_qr_terminal(const uint8_t qrcode[])
{
    int size = qrcodegen_getSize(qrcode);
    int quiet = 2;
    for (int y = -quiet; y < size + quiet; y += 2) {
        for (int x = -quiet; x < size + quiet; x++) {
            bool top    = qrcodegen_getModule(qrcode, x, y);
            bool bottom = (y + 1 < size + quiet)
                              ? qrcodegen_getModule(qrcode, x, y + 1)
                              : false;
            if (top && bottom)      fputs("\xe2\x96\x88", stdout);
            else if (top)           fputs("\xe2\x96\x80", stdout);
            else if (bottom)        fputs("\xe2\x96\x84", stdout);
            else                    fputc(' ', stdout);
        }
        fputc('\n', stdout);
    }
}

static int pair_and_save(void)
{
    if (iot_init_default() != OPRT_OK) return -1;

    iot_on_boarding_config_t ob = {0};
    ob.timeout_ms = 600000;          /* ten minutes to find the app */
    ob.mqtt_disable_tls = true;      /* bring-up profile, as scan-by-app */
    ob.env = PROD;
    strcpy((char *)ob.uuid, DEFAULT_UUID);
    strcpy((char *)ob.authkey, DEFAULT_AUTHKEY);
    strcpy((char *)ob.product_key, DEFAULT_PRODUCT_KEY);

    iot_qrcode_request_t qr_req = {0};
    qr_req.uuid = ob.uuid;
    qr_req.authkey = ob.authkey;
    qr_req.app_id = "";
    qr_req.type = 1;
    qr_req.env = ob.env;
    char qr_url[256] = {0};
    if (iot_get_qrcode_info(&qr_req, qr_url, sizeof(qr_url)) != OPRT_OK) {
        fprintf(stderr, "qrcode info failed\n");
        return -1;
    }
    snprintf(g_qr_url, sizeof(g_qr_url), "%s", qr_url);

    printf("=== Pairing: scan this QR with the Tuya app ===\n\n%s\n\n", qr_url);
    static uint8_t qr_buf[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t tmp_buf[qrcodegen_BUFFER_LEN_MAX];
    if (qrcodegen_encodeText(qr_url, tmp_buf, qr_buf, qrcodegen_Ecc_LOW,
                             qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                             qrcodegen_Mask_AUTO, true)) {
        print_qr_terminal(qr_buf);
        printf("\n");
    }

    printf("waiting for the app to scan (up to 10 min)...\n");
    iot_client_t *client = iot_client_init_on_boarding(&ob);
    if (!client) {
        fprintf(stderr, "on-boarding failed\n");
        return -1;
    }

    printf("=== Activated ===\n"
           "  devid      : %s\n"
           "  schema_id  : %s\n",
           client->devid, client->schema_id);

    /* Keep the product schema the activation fetched, so the steady-state
     * boot restores the real DP definitions instead of the compiled-in set. */
    if (client->schema && client->schema[0]) {
        char tmp[64];
        snprintf(tmp, sizeof(tmp), "%s.tmp", SCHEMA_FILE);
        FILE *f = fopen(tmp, "w");
        if (f) {
            fputs(client->schema, f);
            fclose(f);
            if (rename(tmp, SCHEMA_FILE) != 0) {
                remove(SCHEMA_FILE);
                rename(tmp, SCHEMA_FILE);
            }
        }
    }
    int rc = creds_save(client);
    iot_client_deinit(client);
    printf(rc == 0 ? "credentials saved to %s\n" : "credentials save FAILED\n", CREDS_FILE);
    /* A fresh pairing supersedes any rescue backup from a previous cycle. */
    if (rc == 0) remove(CREDS_BAK);
    return rc;
}

/* ------------------------------------------------------------------------- */

static int ui_snapshot_phase(char *buf, size_t cap)
{
    if (g_phase == PHASE_RUN) return album_app_ui_snapshot(buf, cap);
    const char *name = (g_phase == PHASE_PAIRING) ? "pairing"
                     : (g_phase == PHASE_PAIR_FAILED) ? "pair_failed"
                                                      : "resetting";
    /* bak: a rescue backup exists while waiting for a scan -- the page then
     * offers a factory reset of the previous binding to clear ghost states. */
    int bak = (g_phase == PHASE_PAIRING && access(CREDS_BAK, 0) == 0);
    return snprintf(buf, cap, "{\"phase\":\"%s\",\"qr\":%s,\"bak\":%s}", name,
                    (g_phase == PHASE_PAIRING && g_qr_url[0]) ? "true" : "false",
                    bak ? "true" : "false");
}

/* Pairing-phase self-rescue: factory-reset the PREVIOUS device with the
 * backed-up credentials, clearing a cloud-side ghost binding that keeps
 * rejecting re-scans. Runs on the UI thread; the main thread is parked in
 * the on-boarding wait and does not touch the phase or QR meanwhile. */
static int ui_force_factory(void)
{
    if (g_phase != PHASE_PAIRING) return -1;

    char devid[64], secret[64], local[64], schema_id[80];
    if (creds_load(CREDS_BAK, devid, secret, local, schema_id) != 0) return -1;

    g_phase = PHASE_RESETTING;
    char ecode[64] = {0};
    iot_client_config_t cfg = {
        .mqtt_disable_auto_connect = true,   /* ATOP reset only; no MQTT */
    };
    strncpy(cfg.devid, devid, sizeof(cfg.devid) - 1);
    strncpy(cfg.secret_key, secret, sizeof(cfg.secret_key) - 1);
    strncpy(cfg.local_key, local, sizeof(cfg.local_key) - 1);
    iot_client_t *client = iot_client_init(&cfg);
    int rc = client ? iot_client_reset(client, IOT_RESET_FACTORY, ecode, sizeof(ecode))
                    : OPRT_MALLOC_FAILED;
    if (client && rc != OPRT_OK) iot_client_deinit(client);
    if (rc == OPRT_OK) {
        remove(CREDS_BAK);
        log_tag_info("album", "self-rescue: previous device factory-reset; scan the QR now");
    } else {
        log_tag_warn("album", "self-rescue factory reset failed (%d, code='%s')", rc, ecode);
    }
    g_phase = PHASE_PAIRING;   /* same QR is still valid; go back to waiting */
    return rc == OPRT_OK ? 0 : -1;
}

static const char *ui_qr_url(void)
{
    return (g_phase == PHASE_PAIRING && g_qr_url[0]) ? g_qr_url : NULL;
}

static int ui_reset(int factory)
{
    g_phase = PHASE_RESETTING;
    return album_app_request_reset(factory);
}

static int ui_power_off(void) { return album_app_request_power_off(); }

static const char *ui_album_dir(void)
{
    const char *d = album_app_ui_album_dir();
    return (d && d[0]) ? d : "";
}

/* ------------------------------------------------------------------------- */

int main(int argc, char *argv[])
{
    char devid[64] = {0}, secret[64] = {0}, local[64] = {0}, schema_id[80] = {0};
    const char *album_dir = "album";
    int have_creds = 0;
    int want_pair = 0;
    int argv_creds = 0;
    int argp = 1;

    if (argc >= 2 && !strcmp(argv[1], "--pair")) {
        want_pair = 1;
        argp = 2;
    }
    if (argc - argp >= 3) {
        snprintf(devid, sizeof(devid), "%s", argv[argp]);
        snprintf(secret, sizeof(secret), "%s", argv[argp + 1]);
        snprintf(local, sizeof(local), "%s", argv[argp + 2]);
        if (argc - argp >= 4) album_dir = argv[argp + 3];
        have_creds = 1;
        argv_creds = 1;
    } else {
        if (argc - argp >= 1) album_dir = argv[argp];
        if (!want_pair) {
            have_creds = (creds_load(CREDS_FILE, devid, secret, local, schema_id) == 0);
            if (have_creds) printf("using saved credentials (%s)\n", CREDS_FILE);
        }
    }

    if (album_log_open(NULL) == 0) {
        printf("log file : %s\n", album_log_path());
    } else {
        fprintf(stderr, "log file : open failed, logging to stderr only\n");
    }

    printf("=== PC photo album demo ===\n");
    printf("album    : %s\n", album_dir);

    /* The viewer spans every phase: pairing (QR page), running (frame), and
     * the resetting hop between them driven by its own reset button. */
    album_ui_cbs_t ui_cbs = {
        .snapshot     = ui_snapshot_phase,
        .set_dp       = album_app_ui_set_dp,
        .delete_photo = album_app_ui_delete,
        .play_photo   = album_app_ui_play,
        .album_dir    = ui_album_dir,
        .qr_url       = ui_qr_url,
        .reset_device = ui_reset,
        .force_factory = ui_force_factory,
        .power_off    = ui_power_off,
        .log_tail     = album_log_tail,
        .log_dir      = album_log_dir,
    };
    if (album_ui_start(8080, &ui_cbs) != 0) {
        fprintf(stderr, "viewer failed to start (port busy?); continuing without it\n");
    }

    if (want_pair) {
        remove(CREDS_FILE);
        have_creds = 0;
    }

    for (;;) {
        if (!have_creds) {
            g_phase = PHASE_PAIRING;
            g_qr_url[0] = '\0';
            printf("=== Pairing: QR in the terminal and at http://127.0.0.1:8080 ===\n");
            if (pair_and_save() != 0) {
                g_phase = PHASE_PAIR_FAILED;
                printf("pairing failed; retrying in 5 s\n");
                sleep(5);
                continue;
            }
        }
        if (creds_load(CREDS_FILE, devid, secret, local, schema_id) != 0) {
            have_creds = 0;
            continue;
        }
        have_creds = 1;
        g_qr_url[0] = '\0';
        g_phase = PHASE_RUN;
        printf("devid    : %s\n\n", devid);
        int rc = album_app_run(devid, secret, local, album_dir, schema_id);
        if (rc == 0) break;
        if (argv_creds) {
            /* Credentials came from the command line; after a removal or
             * viewer reset they are dead and cannot be reloaded. */
            printf("device was removed or reset; restart to re-pair\n");
            album_ui_stop();
            return rc;
        }
        printf("=== re-entering pairing (app exit %d) ===\n", rc);
        log_tag_info("album", "re-entering pairing (app exit %d); credentials kept as %s for self-rescue",
                     rc, CREDS_BAK);
        remove(CREDS_BAK);
        rename(CREDS_FILE, CREDS_BAK);
        remove(SCHEMA_FILE);
        album_app_wipe_local_state();
        have_creds = 0;
    }
    album_ui_stop();
    return 0;
}

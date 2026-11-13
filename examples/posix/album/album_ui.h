#ifndef ALBUM_UI_H
#define ALBUM_UI_H

#include <stddef.h>
#include <stdint.h>

/**
 * @brief Local web viewer: a minimal HTTP server bound to 127.0.0.1.
 *
 * Routes: / (embedded viewer page), /api/state (device snapshot JSON),
 * /photo/<name> (album file), POST /api/set?dp=N&value=V (local brightness/
 * screen changes, applied by the main loop), POST /api/play?name=N (local
 * point-play: jump the slideshow), POST /api/delete?name=N,
 * GET /api/qr (pairing QR as SVG; 404 while not pairing),
 * POST /api/reset?scope=rebind|factory (unbind / factory reset, then the
 * process re-enters pairing and the page shows the QR),
 * POST /api/power (clean shutdown; album_power.py takes the port back).
 */
typedef struct {
    /* Fill buf with the state snapshot JSON; return length or -1. */
    int (*snapshot)(char *buf, size_t cap);
    /* Queue a local DP change for the main loop; 0 = queued. */
    int (*set_dp)(uint8_t dp, const char *value);
    /* Queue a local delete (device-side, reported to the cloud); 0 = queued. */
    int (*delete_photo)(const char *name);
    /* Queue a local point-play (slideshow jumps to this photo); 0 = queued. */
    int (*play_photo)(const char *name);
    const char *(*album_dir)(void);
    /* Return the QR payload to render at /api/qr, or NULL when not pairing. */
    const char *(*qr_url)(void);
    /* Queue a device reset (0 = unbind-only rebind, 1 = factory); 0 = queued. */
    int (*reset_device)(int factory);
    /* Pairing-phase self-rescue: factory-reset the previous device from the
     * backed-up credentials (clears a ghost binding); 0 = done. */
    int (*force_factory)(void);
    /* Queue a clean shutdown; 0 = queued. */
    int (*power_off)(void);
    /* Copy the tail of the running log into buf; returns length or -1. */
    int (*log_tail)(char *buf, size_t cap);
    /* Log storage directory, or "". */
    const char *(*log_dir)(void);
} album_ui_cbs_t;

int  album_ui_start(int port, const album_ui_cbs_t *cbs);
void album_ui_stop(void);

#endif

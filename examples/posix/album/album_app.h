#ifndef ALBUM_APP_H
#define ALBUM_APP_H

#include <stddef.h>
#include <stdint.h>

/**
 * @brief Run the PC photo album device demo (one lifecycle: connect, serve,
 * tear down).
 *
 * @param devid       activated device id
 * @param secret_key  device secret key
 * @param local_key   device local key
 * @param album_dir   album storage directory (created if missing)
 * @param schema_id   persisted schema id for upgrade checks ("" = none)
 * @return 0 clean exit, 2 device removed from cloud, 3 reset requested
 *         from the web viewer
 */
int album_app_run(const char *devid, const char *secret_key,
                  const char *local_key, const char *album_dir,
                  const char *schema_id);

/* Web-viewer hooks, wired in album_demo_main: callable in every phase; they
 * reject while the app loop is not running. */
int album_app_ui_snapshot(char *buf, size_t cap);
int album_app_ui_set_dp(uint8_t dp, const char *value);
int album_app_ui_delete(const char *name);
int album_app_ui_play(const char *name);
const char *album_app_ui_album_dir(void);

/* Queue a device reset from the viewer (0 = rebind, 1 = factory); 0 = queued. */
int album_app_request_reset(int factory);

/* Queue a clean shutdown from the viewer; 0 = queued. */
int album_app_request_power_off(void);

/* Drop the persisted DP state; credentials/schema are the caller's files. */
void album_app_wipe_local_state(void);

#endif

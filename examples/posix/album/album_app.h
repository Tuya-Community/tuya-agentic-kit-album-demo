#ifndef ALBUM_APP_H
#define ALBUM_APP_H

/**
 * @brief Run the PC photo album device demo.
 *
 * @param devid       activated device id
 * @param secret_key  device secret key
 * @param local_key   device local key
 * @param album_dir   album storage directory (created if missing)
 * @param schema_id   persisted schema id for upgrade checks ("" = none)
 * @return 0 clean exit, 2 device removed from cloud
 */
int album_app_run(const char *devid, const char *secret_key,
                  const char *local_key, const char *album_dir,
                  const char *schema_id);

#endif

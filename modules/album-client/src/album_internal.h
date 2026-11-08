#ifndef ALBUM_INTERNAL_H
#define ALBUM_INTERNAL_H

#include "album_client.h"
#include "iot_atop.h"
#include "cJSON.h"

struct album_client {
    iot_client_t *iot;
    const pal_t  *pal;
};

/* Shared call plumbing: stamps the PAL-UTC "t" onto `body`, calls
 * iot_atop_call with the given interface version, parses "result" with
 * require-result semantics and propagates rejections. Consumes `body` on
 * every path; owns nothing in `*result` on failure. */
int album_call(album_client_t *ctx, const char *api, const char *version,
               cJSON *body, cJSON **result, iot_atop_rejection_t *rejection);
#endif

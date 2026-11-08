#include "album_internal.h"

#include <string.h>

int album_client_create(iot_client_t *iot, album_client_t **out)
{
    if (!out) return OPRT_INVALID_PARAMETER;
    *out = NULL;
    if (!iot || !iot->pal || !iot->pal->malloc || !iot->pal->free) {
        return OPRT_INVALID_PARAMETER;
    }
    album_client_t *ctx = iot->pal->malloc(sizeof(*ctx));
    if (!ctx) return OPRT_MALLOC_FAILED;
    memset(ctx, 0, sizeof(*ctx));
    ctx->iot = iot;
    ctx->pal = iot->pal;
    *out = ctx;
    return OPRT_OK;
}

void album_client_destroy(album_client_t *client)
{
    if (client) client->pal->free(client);
}

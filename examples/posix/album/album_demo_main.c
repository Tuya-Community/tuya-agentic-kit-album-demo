/**
 * @file album_demo_main.c
 * @brief Entry point for the PC photo album demo.
 *
 * Run an activated device as a cloud photo frame: App-pushed photos land in
 * the album directory, the frame DP set (slideshow/screen/brightness/
 * schedule/cloud-album) is wired to the cloud, and the terminal log plays
 * the slideshow until the web viewer (later phase) takes over displaying.
 *
 * Usage:
 *   ./album_demo <devid> <secret_key> <local_key> [album_dir]
 *
 * Get the credentials from the activation demo (examples/posix/pair/
 * api-activate). The album dir defaults to ./album; DP state persists as
 * album_dp_state.json / album_schema.json next to the binary.
 */

#include <stdio.h>
#include <stdlib.h>

#include "album_app.h"

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr,
                "Usage: %s <devid> <secret_key> <local_key> [album_dir]\n"
                "  (get these from the activation demo's output)\n",
                argv[0]);
        return 1;
    }

    const char *devid      = argv[1];
    const char *secret_key = argv[2];
    const char *local_key  = argv[3];
    const char *album_dir  = (argc >= 5) ? argv[4] : "album";

    printf("=== PC photo album demo ===\n");
    printf("devid    : %s\n", devid);
    printf("album    : %s\n\n", album_dir);

    return album_app_run(devid, secret_key, local_key, album_dir);
}

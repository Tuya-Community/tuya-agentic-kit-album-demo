/*
 * album_log.c -- File half of the album demo log tee.
 *
 * The default location is $HOME/album_logs/, deliberately outside the source
 * tree: the tree is file-synced in some setups (mutagen), where a file that
 * grows while the demo runs would resync on every watch cycle -- or be
 * deleted as an unexpected file under a one-way mirror. ALBUM_LOG_PATH
 * overrides the location for anyone who wants it inside the tree anyway.
 */

#include "album_log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

static FILE *g_log_fp;
static char g_log_path[512];

int album_log_open(const char *path)
{
    if (g_log_fp) return 0;

    char generated[560];
    const char *target = path;
    if (!target || !*target) target = getenv("ALBUM_LOG_PATH");
    if (!target || !*target) {
        const char *home = getenv("HOME");
        if (!home || !*home) home = ".";
        char dir[448], ts[24];
        time_t now = time(NULL);
        struct tm tmv;
        localtime_r(&now, &tmv);
        strftime(ts, sizeof ts, "%Y%m%d_%H%M%S", &tmv);
        snprintf(dir, sizeof dir, "%s/album_logs", home);
        mkdir(dir, 0755); /* EEXIST is fine */
        snprintf(generated, sizeof generated, "%s/album_%s.log", dir, ts);
        target = generated;
    }

    FILE *f = fopen(target, "w");
    if (!f) return -1;
    g_log_fp = f;
    snprintf(g_log_path, sizeof g_log_path, "%s", target);
    return 0;
}

const char *album_log_path(void)
{
    return g_log_fp ? g_log_path : NULL;
}

void album_log_close(void)
{
    if (!g_log_fp) return;
    fclose(g_log_fp); /* lines are fflush'ed as written */
    g_log_fp = NULL;
}

void album_log_write(int level, const char *tag, const char *fmt, ...)
{
    static const char *L[] = { "-", "E", "W", "I", "D" };
    /* LOG_ERROR..LOG_DEBUG == 1..4 (common/log.h); kept as literals so this
     * TU does not depend on the facade header it remaps. */
    const char *lc = (level >= 1 && level <= 4) ? L[level] : "?";

    char ts[16];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(ts, sizeof ts, "%H:%M:%S", &tmv);

    char line[1024];
    int head = snprintf(line, sizeof line, "%s [%s] [%s] ",
                        ts, lc, tag ? tag : "");
    if (head < 0) return;
    if (head >= (int)sizeof line) head = (int)sizeof line - 1;

    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + head, sizeof line - (size_t)head, fmt ? fmt : "", ap);
    va_end(ap);

    flockfile(stderr);
    fputs(line, stderr);
    fputc('\n', stderr);
    funlockfile(stderr);

    if (g_log_fp) {
        flockfile(g_log_fp);
        fputs(line, g_log_fp);
        fputc('\n', g_log_fp);
        funlockfile(g_log_fp);
        fflush(g_log_fp);
    }
}

/*
 * album_log.h -- Tee sink for the album demo: every SDK log line goes to
 * stderr (unchanged) and, once album_log_open() has run, to a file too.
 */
#ifndef ALBUM_LOG_H
#define ALBUM_LOG_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Open the log file. path NULL/"" picks $ALBUM_LOG_PATH, else
 * $HOME/album_logs/album_<YYYYmmdd_HHMMSS>.log. Returns 0 on success.
 * Until it is called, album_log_write() passes through to stderr only,
 * so other executables in this build keep stock behavior. */
int album_log_open(const char *path);

/* Path of the open log file, or NULL while closed. */
const char *album_log_path(void);

/* Directory holding the open log file ("" while closed). */
const char *album_log_dir(void);

/* Copy the last (cap-1) bytes of the open log file into buf; returns the
 * byte count, or -1 while closed or unreadable. The head may be a partial
 * line (the window starts mid-file). */
int album_log_tail(char *buf, size_t cap);

void album_log_close(void);

/* AGENTIC_KIT_LOG remap target (via album/agentic_kit_config.h) --
 * not meant to be called directly. */
void album_log_write(int level, const char *tag, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* ALBUM_LOG_H */

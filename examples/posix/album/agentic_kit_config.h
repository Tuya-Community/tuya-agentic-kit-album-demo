/*
 * agentic_kit_config.h -- integrator override pickup for the POSIX examples
 * build (common/log.h picks this file up from the include path before any
 * knob default). Remaps the SDK log dispatch to the album demo's tee sink:
 * stderr plus a file under $HOME/album_logs/ once album_log_open() ran.
 *
 * The album/ directory rides agentic_kit_common's PUBLIC include path in
 * examples/posix/CMakeLists.txt, so every target compiling SDK sources in
 * this build sees the same remap (log.h's iron rule). Executables that never
 * call album_log_open() log to stderr exactly as before. Builds that do not
 * process examples/posix (root CI, ESP-IDF) never see this file.
 */
#ifndef ALBUM_KIT_CONFIG_H
#define ALBUM_KIT_CONFIG_H

#include "album_log.h"

#define AGENTIC_KIT_LOG(level, tag, fmt, ...) \
    album_log_write((level), (tag), (fmt), ##__VA_ARGS__)

#endif /* ALBUM_KIT_CONFIG_H */

/**
 * @file album_ui.c
 * @brief Minimal local HTTP server for the PC photo frame viewer.
 *
 * One connection at a time (Connection: close); a single viewer polling
 * once a second is the entire expected load. Bound to loopback only —
 * this is a local screen, not a service. File serving validates names
 * against the cloud leaf-name charset so the album dir cannot be escaped.
 */

#include "album_ui.h"
#include "album_ui_html.h"
#include "pal.h"
#include "qrcodegen.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TAG "[ui]"

extern const pal_t *tai_pal_posix(void);

static album_ui_cbs_t s_cbs;
static volatile int s_running;
static int s_listen = -1;
static void *s_thread;

static void *ui_thread(void *arg);

int album_ui_start(int port, const album_ui_cbs_t *cbs)
{
    if (!cbs || !cbs->snapshot || !cbs->album_dir) return -1;
    s_cbs = *cbs;
    s_running = 1;

    s_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen < 0) return -1;
    int one = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(s_listen, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(s_listen, 4) != 0) {
        perror(TAG " listen");
        close(s_listen);
        s_listen = -1;
        return -1;
    }

    if (tai_pal_posix()->thread_create(&s_thread, ui_thread, NULL) != 0) {
        close(s_listen);
        s_listen = -1;
        return -1;
    }
    printf(TAG " viewer on http://127.0.0.1:%d\n", port);
    return 0;
}

void album_ui_stop(void)
{
    s_running = 0;
    if (s_listen >= 0) {
        shutdown(s_listen, SHUT_RDWR);
        close(s_listen);
        s_listen = -1;
    }
    if (s_thread) {
        tai_pal_posix()->thread_join(s_thread);
        s_thread = NULL;
    }
}

/* ---- helpers -------------------------------------------------------------- */

static int send_all(int fd, const void *data, size_t len)
{
    const char *p = (const char *)data;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void respond(int fd, int code, const char *ctype,
                    const void *body, size_t len)
{
    char head[256];
    const char *reason = (code == 200) ? "OK"
                       : (code == 204) ? "No Content"
                       : (code == 400) ? "Bad Request"
                       : "Not Found";
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     code, reason, ctype, len);
    if (send_all(fd, head, (size_t)n) == 0 && body && len) {
        send_all(fd, body, len);
    }
}

/* Percent-decode in place ('+' -> space). */
static void url_decode(char *s)
{
    char *w = s;
    for (; *s; ++s) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *w++ = (char)strtol(hex, NULL, 16);
            s += 2;
        } else if (*s == '+') {
            *w++ = ' ';
        } else {
            *w++ = *s;
        }
    }
    *w = '\0';
}

/* Find query parameter (already-decoded copy) by name. */
static int query_param(const char *query, const char *key,
                       char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = query;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            size_t vlen = seg - klen - 1;
            if (vlen >= cap) return -1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            url_decode(out);
            return 0;
        }
        p = amp ? amp + 1 : NULL;
    }
    return -1;
}

/* Cloud leaf-name charset: no traversal, no separators, no leading dot. */
static int valid_name(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n > 64 || name[0] == '.') return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = name[i];
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return strstr(name, "..") == NULL;
}

static void serve_photo(int fd, const char *name)
{
    if (!valid_name(name)) {
        respond(fd, 400, "text/plain", "bad name", 8);
        return;
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", s_cbs.album_dir(), name);
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        respond(fd, 404, "text/plain", "not found", 9);
        return;
    }
    const char *dot = strrchr(name, '.');
    const char *mime = "application/octet-stream";
    if (dot) {
        if (!strcasecmp(dot, ".jpg") || !strcasecmp(dot, ".jpeg")) mime = "image/jpeg";
        else if (!strcasecmp(dot, ".png")) mime = "image/png";
        else if (!strcasecmp(dot, ".mp4")) mime = "video/mp4";
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        respond(fd, 404, "text/plain", "not found", 9);
        return;
    }
    char head[256];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                     "Content-Length: %lld\r\nCache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     mime, (long long)st.st_size);
    if (send_all(fd, head, (size_t)n) != 0) { fclose(f); return; }
    char buf[16 * 1024];
    size_t r;
    while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (send_all(fd, buf, r) != 0) break;
    }
    fclose(f);
}

/* Pairing QR as SVG: one black rect per dark module on a white quiet zone.
 * The viewer page shows it full-screen during the pairing phase. */
static void serve_qr(int fd, const char *text)
{
    static uint8_t qr[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t tmp[qrcodegen_BUFFER_LEN_MAX];
    if (!qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_LOW,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true)) {
        respond(fd, 404, "text/plain", "encode failed", 13);
        return;
    }
    int size = qrcodegen_getSize(qr);
    int quiet = 4;   /* spec-recommended quiet zone */
    int total = size + 2 * quiet;
    static char svg[96 * 1024];
    int n = snprintf(svg, sizeof(svg),
                     "<svg xmlns='http://www.w3.org/2000/svg' width='%d' height='%d' "
                     "viewBox='0 0 %d %d' shape-rendering='crispEdges'>"
                     "<rect width='100%%' height='100%%' fill='#fff'/>",
                     total, total, total, total);
    for (int y = 0; y < size && n > 0 && (size_t)n < sizeof(svg) - 64; ++y) {
        for (int x = 0; x < size; ++x) {
            if ((size_t)n >= sizeof(svg) - 64) break;
            if (qrcodegen_getModule(qr, x, y)) {
                n += snprintf(svg + n, sizeof(svg) - (size_t)n,
                              "<rect x='%d' y='%d' width='1' height='1'/>",
                              x + quiet, y + quiet);
            }
        }
    }
    if (n > 0 && (size_t)n < sizeof(svg) - 8) {
        n += snprintf(svg + n, sizeof(svg) - (size_t)n, "</svg>");
        respond(fd, 200, "image/svg+xml", svg, (size_t)n);
    } else {
        respond(fd, 404, "text/plain", "svg overflow", 11);
    }
}

/* ---- log viewer helpers ---------------------------------------------------- */

static void serve_log_tail(int fd)
{
    static char buf[32 * 1024];
    int n = s_cbs.log_tail ? s_cbs.log_tail(buf, sizeof(buf)) : -1;
    if (n < 0) {
        respond(fd, 404, "text/plain", "no log", 6);
        return;
    }
    respond(fd, 200, "text/plain; charset=utf-8", buf, (size_t)n);
}

static int name_desc(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);   /* timestamped names */
}

static void serve_logfiles(int fd)
{
    const char *dir = s_cbs.log_dir ? s_cbs.log_dir() : "";
    if (!dir[0]) {
        respond(fd, 404, "text/plain", "no log", 6);
        return;
    }
    static char buf[64 * 1024];
    int n = snprintf(buf, sizeof(buf), "{\"dir\":\"");
    for (const char *p = dir; *p && (size_t)n < sizeof(buf) - 16; ++p) {
        if (*p == '"' || *p == '\\') buf[n++] = '\\';
        buf[n++] = *p;
    }
    n += snprintf(buf + n, sizeof(buf) - (size_t)n, "\",\"files\":[");

    static char names[200][80];
    int total = 0;
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL && total < 200) {
            if (!valid_name(e->d_name)) continue;
            snprintf(names[total], sizeof(names[0]), "%s", e->d_name);
            total++;
        }
        closedir(d);
    }
    qsort(names, (size_t)total, sizeof(names[0]), name_desc);

    int count = 0;
    for (int i = 0; i < total; ++i) {
        if ((size_t)n >= sizeof(buf) - 160) break;
        char path[560];
        struct stat st;
        char mt[24] = "-";
        long long sz = 0;
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        if (stat(path, &st) == 0 && !S_ISDIR(st.st_mode)) {
            sz = (long long)st.st_size;
            struct tm tmv;
            localtime_r(&st.st_mtime, &tmv);
            strftime(mt, sizeof(mt), "%Y-%m-%d %H:%M", &tmv);
        }
        n += snprintf(buf + n, sizeof(buf) - (size_t)n,
                      "%s{\"name\":\"%s\",\"size\":%lld,\"mtime\":\"%s\"}",
                      count ? "," : "", names[i], sz, mt);
        count++;
    }
    n += snprintf(buf + n, sizeof(buf) - (size_t)n, "]}");
    respond(fd, 200, "application/json; charset=utf-8", buf, (size_t)n);
}

static void serve_logfile(int fd, const char *name)
{
    const char *dir = s_cbs.log_dir ? s_cbs.log_dir() : "";
    if (!valid_name(name) || !dir[0]) {
        respond(fd, 400, "text/plain", "bad name", 8);
        return;
    }
    char path[560];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    struct stat st;
    if (stat(path, &st) != 0 || S_ISDIR(st.st_mode)) {
        respond(fd, 404, "text/plain", "not found", 9);
        return;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        respond(fd, 404, "text/plain", "not found", 9);
        return;
    }
    char head[256];
    int n = snprintf(head, sizeof(head),
                     "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                     "Content-Length: %lld\r\nCache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     (long long)st.st_size);
    if (send_all(fd, head, (size_t)n) == 0) {
        char buf[16 * 1024];
        size_t r;
        while ((r = fread(buf, 1, sizeof(buf), f)) > 0) {
            if (send_all(fd, buf, r) != 0) break;
        }
    }
    fclose(f);
}

/* Best-effort native folder open: Explorer on WSL, xdg-open/open elsewhere. */
static void open_log_folder(int fd)
{
    const char *dir = s_cbs.log_dir ? s_cbs.log_dir() : "";
    if (!dir[0]) {
        respond(fd, 404, "text/plain", "no log", 6);
        return;
    }
    char cmd[640];
#ifdef __APPLE__
    snprintf(cmd, sizeof(cmd), "open '%s' >/dev/null 2>&1 &", dir);
#else
    int wsl = 0;
    FILE *v = fopen("/proc/version", "r");
    if (v) {
        char b[256];
        if (fgets(b, sizeof(b), v)) wsl = (strstr(b, "icrosoft") != NULL);
        fclose(v);
    }
    if (wsl) {
        snprintf(cmd, sizeof(cmd),
                 "p=$(wslpath -w '%s' 2>/dev/null) && explorer.exe \"$p\" "
                 ">/dev/null 2>&1 &", dir);
    } else {
        snprintf(cmd, sizeof(cmd), "xdg-open '%s' >/dev/null 2>&1 &", dir);
    }
#endif
    system(cmd);
    respond(fd, 204, "text/plain", "", 0);
}

static void handle(int fd)
{
    char req[4096];
    size_t used = 0;
    /* Request head only; body is never read (POSTs carry their data in the
     * query string). */
    for (;;) {
        int hdr_end = -1;
        for (size_t i = 0; i + 3 < used; ++i) {
            if (req[i] == '\r' && req[i + 1] == '\n' && req[i + 2] == '\r' && req[i + 3] == '\n') {
                hdr_end = (int)i;
                break;
            }
        }
        if (hdr_end >= 0) break;
        if (used >= sizeof(req)) { respond(fd, 400, "text/plain", "too large", 9); return; }
        ssize_t n = recv(fd, req + used, sizeof(req) - used, 0);
        if (n <= 0) return;
        used += (size_t)n;
    }
    req[used] = '\0';

    char method[8] = {0}, path[1024] = {0};
    if (sscanf(req, "%7s %1023s", method, path) != 2) {
        respond(fd, 400, "text/plain", "bad request", 11);
        return;
    }
    char *query = strchr(path, '?');
    if (query) *query++ = '\0';

    if (!strcmp(method, "GET") && !strcmp(path, "/")) {
        respond(fd, 200, "text/html; charset=utf-8",
                ALBUM_UI_HTML, sizeof(ALBUM_UI_HTML) - 1);
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(path, "/api/state")) {
        char *buf = (char *)malloc(96 * 1024);
        if (!buf) { respond(fd, 400, "text/plain", "oom", 3); return; }
        int n = s_cbs.snapshot(buf, 96 * 1024);
        if (n > 0) respond(fd, 200, "application/json; charset=utf-8", buf, (size_t)n);
        else respond(fd, 400, "application/json", "{}", 2);
        free(buf);
        return;
    }
    if (!strcmp(method, "GET") && !strncmp(path, "/photo/", 7)) {
        char name[80];
        snprintf(name, sizeof(name), "%s", path + 7);
        url_decode(name);
        serve_photo(fd, name);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/set") && query) {
        char dps[8] = {0}, val[32] = {0};
        if (query_param(query, "dp", dps, sizeof(dps)) != 0 ||
            query_param(query, "value", val, sizeof(val)) != 0) {
            respond(fd, 400, "text/plain", "bad args", 8);
            return;
        }
        int dp = atoi(dps);
        if (dp <= 0 || dp > 255 || !s_cbs.set_dp ||
            s_cbs.set_dp((uint8_t)dp, val) != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/play") && query) {
        char name[80];
        if (query_param(query, "name", name, sizeof(name)) != 0 || !valid_name(name) ||
            !s_cbs.play_photo || s_cbs.play_photo(name) != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/delete") && query) {
        char name[80];
        if (query_param(query, "name", name, sizeof(name)) != 0 || !valid_name(name) ||
            !s_cbs.delete_photo || s_cbs.delete_photo(name) != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(path, "/api/qr")) {
        const char *url = s_cbs.qr_url ? s_cbs.qr_url() : NULL;
        if (url && url[0]) serve_qr(fd, url);
        else respond(fd, 404, "text/plain", "no qr", 6);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/reset") && query) {
        char scope[16] = {0};
        if (query_param(query, "scope", scope, sizeof(scope)) != 0 ||
            (strcmp(scope, "rebind") && strcmp(scope, "factory")) ||
            !s_cbs.reset_device || s_cbs.reset_device(!strcmp(scope, "factory")) != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/force-factory")) {
        if (!s_cbs.force_factory || s_cbs.force_factory() != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(path, "/api/log")) {
        serve_log_tail(fd);
        return;
    }
    if (!strcmp(method, "GET") && !strcmp(path, "/api/logfiles")) {
        serve_logfiles(fd);
        return;
    }
    if (!strcmp(method, "GET") && !strncmp(path, "/logfile/", 9)) {
        char name[80];
        snprintf(name, sizeof(name), "%s", path + 9);
        url_decode(name);
        serve_logfile(fd, name);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/logfolder/open")) {
        open_log_folder(fd);
        return;
    }
    if (!strcmp(method, "POST") && !strcmp(path, "/api/power")) {
        if (!s_cbs.power_off || s_cbs.power_off() != 0) {
            respond(fd, 400, "text/plain", "rejected", 8);
            return;
        }
        respond(fd, 204, "text/plain", "", 0);
        return;
    }
    respond(fd, 404, "text/plain", "not found", 9);
}

static void *ui_thread(void *arg)
{
    (void)arg;
    while (s_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(s_listen, &rfds);
        struct timeval tv = { 0, 200 * 1000 };
        int n = select(s_listen + 1, &rfds, NULL, NULL, &tv);
        if (n <= 0 || !s_running) continue;
        int fd = accept(s_listen, NULL, NULL);
        if (fd < 0) continue;

        struct timeval rtv = { 3, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &rtv, sizeof(rtv));
        handle(fd);
        close(fd);
    }
    return NULL;
}

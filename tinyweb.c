/*
 * tinyweb — a very small static-file HTTP server.
 *
 * One file, no dependencies, no dynamic loader in the container image.
 *
 *   tinyweb [config]              serve
 *   tinyweb --healthcheck [conf]  probe 127.0.0.1 and exit 0/1
 *   tinyweb --help | --version
 *
 * Supported config directives:
 *   worker_processes N;
 *   server { listen PORT; server_name NAME; root PATH; index FILE;
 *            error_page CODE PATH; location PREFIX { root PATH; } }
 *
 * Not supported on purpose: TLS, gzip, ranges, autoindex, CGI, rewrites.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
# include <sys/sendfile.h>
#endif

#ifndef MSG_NOSIGNAL
# define MSG_NOSIGNAL 0
#endif

/* We provide our own snprintf (see below) so that no libc printf
 * machinery is linked in. Some libc headers define it as a macro. */
#ifdef snprintf
# undef snprintf
#endif

/* Overridable at build time: make static VERSION=1.2.3 */
#ifndef TINYWEB_VERSION
# define TINYWEB_VERSION "1.0"
#endif

#define PATHLEN        1024
#define MAX_SERVERS    4
#define MAX_LOCATIONS  16
#define MAX_ERRORS      8
#define MAX_WORKERS    64
#define MAX_HEADER    8192
#define MAX_REQUESTS   100
#define DEFAULT_CONF   "/etc/tinyweb/tinyweb.conf"
#define MAX_CONF      (64 * 1024)

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void copy_str(char *dst, const char *src, size_t n)
{
    if (n == 0)
        return;
    size_t len = strlen(src);
    if (len >= n)
        len = n - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static void trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t')
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r'))
        s[--n] = '\0';
}

static int ieq(const char *a, const char *b)
{
    return strcasecmp(a, b) == 0;
}

/* A small errno table instead of strerror(): that saves ~2 KB of
 * message strings we would otherwise carry for every errno. */
static const char *errno_str(int e)
{
    switch (e) {
    case EACCES:        return "permission denied";
    case EADDRINUSE:    return "address already in use";
    case EADDRNOTAVAIL: return "address not available";
    case EAGAIN:        return "resource temporarily unavailable";
    case EINTR:         return "interrupted";
    case EMFILE:        return "too many open files";
    case ENOENT:        return "no such file or directory";
    case ENOMEM:        return "out of memory";
    case ENOTDIR:       return "not a directory";
    default:            return "system error";
    }
}

static int parse_uint(const char *s, long max, long *out)
{
    long v = 0;
    if (*s == '\0')
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
        if (v > max)
            return -1;
    }
    *out = v;
    return 0;
}

/* ------------------------------------------------------------------ */
/* formatting                                                          */
/* ------------------------------------------------------------------ */
/*
 * musl's printf machinery is ~11 KB once you count printf_core, fmt_fp
 * (float support we never use), vfprintf and the strerror table that
 * vfprintf drags in. All we need is %s, %d, %u, %zu, %lx and %c, so
 * these two functions replace it outright and keep every call site
 * unchanged.
 */

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;      /* number of bytes the output would need */
} outbuf_t;

static void ob_put(outbuf_t *o, const char *s, size_t n)
{
    if (o->cap > 1 && o->len < o->cap - 1) {
        size_t room = o->cap - 1 - o->len;
        memcpy(o->buf + o->len, s, n < room ? n : room);
    }
    o->len += n;
}

static void ob_ch(outbuf_t *o, char c)
{
    ob_put(o, &c, 1);
}

static void ob_uint(outbuf_t *o, unsigned long v, unsigned base)
{
    char tmp[32];
    size_t i = 0;
    do {
        unsigned d = (unsigned)(v % base);
        tmp[i++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= base;
    } while (v != 0);

    char out[32];
    size_t j = 0;
    while (i > 0)
        out[j++] = tmp[--i];
    ob_put(o, out, j);
}

static int vfmt(char *buf, size_t cap, const char *fmt, va_list ap)
{
    outbuf_t o = { buf, cap, 0 };

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            ob_ch(&o, *p);
            continue;
        }
        p++;

        int is_long = 0;
        int is_size = 0;
        while (*p == 'l' || *p == 'z') {
            if (*p == 'l')
                is_long = 1;
            else
                is_size = 1;
            p++;
        }

        switch (*p) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            ob_put(&o, s ? s : "(null)", strlen(s ? s : "(null)"));
            break;
        }
        case 'c':
            ob_ch(&o, (char)va_arg(ap, int));
            break;
        case 'd': {
            long v = is_long ? va_arg(ap, long) : (long)va_arg(ap, int);
            if (v < 0) {
                ob_ch(&o, '-');
                ob_uint(&o, (unsigned long)(-(v + 1)) + 1, 10);
            } else {
                ob_uint(&o, (unsigned long)v, 10);
            }
            break;
        }
        case 'u':
        case 'x': {
            unsigned long v;
            if (is_size)
                v = (unsigned long)va_arg(ap, size_t);
            else if (is_long)
                v = va_arg(ap, unsigned long);
            else
                v = (unsigned long)va_arg(ap, unsigned int);
            ob_uint(&o, v, *p == 'x' ? 16 : 10);
            break;
        }
        case '%':
            ob_ch(&o, '%');
            break;
        case '\0':
            p--;
            break;
        default:
            ob_ch(&o, '%');
            ob_ch(&o, *p);
            break;
        }
    }

    if (o.cap > 0)
        o.buf[o.len < o.cap ? o.len : o.cap - 1] = '\0';
    return (int)o.len;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfmt(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

static void emit(int fd, const char *prefix, const char *fmt, va_list ap)
{
    char b[512];
    int n = vfmt(b, sizeof b, fmt, ap);

    if (prefix && *prefix)
        (void)!write(fd, prefix, strlen(prefix));
    if (n > 0)
        (void)!write(fd, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
    (void)!write(fd, "\n", 1);
}

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    emit(STDERR_FILENO, "tinyweb: ", fmt, ap);
    va_end(ap);
    exit(EXIT_FAILURE);
}

static void warnf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    emit(STDERR_FILENO, "tinyweb: ", fmt, ap);
    va_end(ap);
}

static void cfgerr(int line, const char *fmt, ...)
{
    char head[64];
    snprintf(head, sizeof head, "tinyweb: config error on line %d: ", line);

    va_list ap;
    va_start(ap, fmt);
    emit(STDERR_FILENO, head, fmt, ap);
    va_end(ap);
    exit(EXIT_FAILURE);
}

static void say(const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vfmt(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0)
        (void)!write(STDOUT_FILENO, b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

/* ------------------------------------------------------------------ */
/* configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    char prefix[PATHLEN];
    char root[PATHLEN];
    char root_real[PATHLEN];
    int  has_root;
} location_t;

typedef struct {
    int   port;
    char  server_name[256];
    char  root[PATHLEN];
    char  root_real[PATHLEN];
    char  index[128];
    location_t loc[MAX_LOCATIONS];
    int   nloc;
    struct { int code; char path[PATHLEN]; } err[MAX_ERRORS];
    int   nerr;
} server_t;

typedef struct {
    int      workers;
    server_t srv[MAX_SERVERS];
    int      nsrv;
} config_t;

typedef enum { T_EOF, T_WORD, T_LBRACE, T_RBRACE, T_SEMI } token_t;

typedef struct {
    char   *p;
    int     line;
    token_t type;
    char    word[PATHLEN];
} lexer_t;

static char conf_buf[MAX_CONF];

static char *read_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        die("cannot open config %s: %s", path, errno_str(errno));

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0)
        die("cannot stat config %s", path);
    if ((size_t)st.st_size >= sizeof conf_buf)
        die("config %s is too large (max %d bytes)", path, MAX_CONF - 1);

    size_t size = (size_t)st.st_size;
    size_t off = 0;
    while (off < size) {
        ssize_t n = read(fd, conf_buf + off, size - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            die("cannot read config %s: %s", path, errno_str(errno));
        }
        if (n == 0)
            break;
        off += (size_t)n;
    }
    conf_buf[off] = '\0';
    close(fd);
    return conf_buf;
}

static void lex_skip(lexer_t *l)
{
    for (;;) {
        while (*l->p == ' ' || *l->p == '\t' || *l->p == '\r')
            l->p++;
        if (*l->p == '\n') {
            l->line++;
            l->p++;
            continue;
        }
        if (*l->p == '#') {
            while (*l->p && *l->p != '\n')
                l->p++;
            continue;
        }
        break;
    }
}

static token_t lex_next(lexer_t *l)
{
    lex_skip(l);

    if (*l->p == '\0')
        return l->type = T_EOF;

    char c = *l->p;
    if (c == '{' || c == '}' || c == ';') {
        l->p++;
        return l->type = (c == '{') ? T_LBRACE : (c == '}') ? T_RBRACE : T_SEMI;
    }

    size_t n = 0;
    if (c == '"' || c == '\'') {
        char quote = c;
        l->p++;
        while (*l->p && *l->p != quote) {
            if (*l->p == '\\' && l->p[1])
                l->p++;
            if (n + 1 < sizeof l->word)
                l->word[n++] = *l->p;
            l->p++;
        }
        if (*l->p != quote)
            cfgerr(l->line, "unterminated quoted string");
        l->p++;
    } else {
        while (*l->p && !strchr(" \t\r\n;{}#", *l->p)) {
            if (n + 1 < sizeof l->word)
                l->word[n++] = *l->p;
            l->p++;
        }
    }
    l->word[n] = '\0';
    return l->type = T_WORD;
}

static void need_word(lexer_t *l, char *out, size_t n, const char *what)
{
    if (lex_next(l) != T_WORD)
        cfgerr(l->line, "%s: expected a value", what);
    copy_str(out, l->word, n);
}

static void need_semi(lexer_t *l, const char *what)
{
    if (lex_next(l) != T_SEMI)
        cfgerr(l->line, "%s: expected ';'", what);
}

static void need_lbrace(lexer_t *l, const char *what)
{
    if (lex_next(l) != T_LBRACE)
        cfgerr(l->line, "%s: expected '{'", what);
}

static int parse_port(lexer_t *l, const char *what)
{
    char buf[32];
    need_word(l, buf, sizeof buf, what);
    long v = 0;
    if (parse_uint(buf, 65535, &v) != 0 || v < 1)
        cfgerr(l->line, "%s: invalid port '%s'", what, buf);
    return (int)v;
}

static void parse_location(lexer_t *l, server_t *s)
{
    if (s->nloc >= MAX_LOCATIONS)
        cfgerr(l->line, "too many location blocks (max %d)", MAX_LOCATIONS);

    location_t *loc = &s->loc[s->nloc];
    memset(loc, 0, sizeof *loc);

    char prefix[PATHLEN];
    need_word(l, prefix, sizeof prefix, "location");
    if (prefix[0] != '/')
        cfgerr(l->line, "location prefix must start with '/'");
    copy_str(loc->prefix, prefix, sizeof loc->prefix);

    need_lbrace(l, "location");
    for (;;) {
        token_t t = lex_next(l);
        if (t == T_RBRACE)
            break;
        if (t == T_EOF)
            cfgerr(l->line, "unexpected end of file inside location block");
        if (t != T_WORD)
            cfgerr(l->line, "expected a directive inside location block");

        if (ieq(l->word, "root")) {
            need_word(l, loc->root, sizeof loc->root, "root");
            loc->has_root = 1;
            need_semi(l, "root");
        } else {
            cfgerr(l->line, "unknown directive '%s' in location block", l->word);
        }
    }
    s->nloc++;
}

static void parse_server(config_t *cfg, lexer_t *l)
{
    if (cfg->nsrv >= MAX_SERVERS)
        cfgerr(l->line, "too many server blocks (max %d)", MAX_SERVERS);

    server_t *s = &cfg->srv[cfg->nsrv++];
    memset(s, 0, sizeof *s);
    s->port = 8080;
    copy_str(s->server_name, "_", sizeof s->server_name);
    copy_str(s->root, "/var/www", sizeof s->root);
    copy_str(s->index, "index.html", sizeof s->index);

    need_lbrace(l, "server");

    for (;;) {
        token_t t = lex_next(l);
        if (t == T_RBRACE)
            break;
        if (t == T_EOF)
            cfgerr(l->line, "unexpected end of file inside server block");
        if (t != T_WORD)
            cfgerr(l->line, "expected a directive inside server block");

        if (ieq(l->word, "listen")) {
            s->port = parse_port(l, "listen");
            need_semi(l, "listen");
        } else if (ieq(l->word, "server_name")) {
            need_word(l, s->server_name, sizeof s->server_name, "server_name");
            need_semi(l, "server_name");
        } else if (ieq(l->word, "root")) {
            need_word(l, s->root, sizeof s->root, "root");
            need_semi(l, "root");
        } else if (ieq(l->word, "index")) {
            need_word(l, s->index, sizeof s->index, "index");
            need_semi(l, "index");
        } else if (ieq(l->word, "error_page")) {
            if (s->nerr >= MAX_ERRORS)
                cfgerr(l->line, "too many error_page directives (max %d)", MAX_ERRORS);
            char codebuf[16];
            need_word(l, codebuf, sizeof codebuf, "error_page");
            long code = 0;
            if (parse_uint(codebuf, 599, &code) != 0 || code < 100)
                cfgerr(l->line, "error_page: invalid status '%s'", codebuf);
            s->err[s->nerr].code = (int)code;
            need_word(l, s->err[s->nerr].path, sizeof s->err[s->nerr].path, "error_page");
            s->nerr++;
            need_semi(l, "error_page");
        } else if (ieq(l->word, "location")) {
            parse_location(l, s);
        } else {
            cfgerr(l->line, "unknown directive '%s' in server block", l->word);
        }
    }
}

static void parse_config(config_t *cfg, const char *path)
{
    char *buf = read_file(path);
    lexer_t l = { .p = buf, .line = 1, .type = T_EOF, .word = "" };

    for (;;) {
        token_t t = lex_next(&l);
        if (t == T_EOF)
            break;
        if (t != T_WORD)
            cfgerr(l.line, "expected a directive at top level");

        if (ieq(l.word, "worker_processes")) {
            char buf2[32];
            need_word(&l, buf2, sizeof buf2, "worker_processes");
            long v = 0;
            if (parse_uint(buf2, MAX_WORKERS, &v) != 0 || v < 1)
                cfgerr(l.line, "worker_processes: invalid value '%s'", buf2);
            cfg->workers = (int)v;
            need_semi(&l, "worker_processes");
        } else if (ieq(l.word, "server")) {
            parse_server(cfg, &l);
        } else {
            cfgerr(l.line, "unknown directive '%s'", l.word);
        }
    }
}

static void check_config(config_t *cfg)
{
    if (cfg->nsrv == 0)
        die("config has no server block");

    for (int i = 0; i < cfg->nsrv; i++) {
        server_t *s = &cfg->srv[i];
        if (!realpath(s->root, s->root_real))
            die("root '%s' for server %d: %s", s->root, i, errno_str(errno));
        for (int j = 0; j < s->nloc; j++) {
            location_t *loc = &s->loc[j];
            if (loc->has_root) {
                if (!realpath(loc->root, loc->root_real))
                    die("location root '%s': %s", loc->root, errno_str(errno));
            } else {
                copy_str(loc->root, s->root, sizeof loc->root);
                copy_str(loc->root_real, s->root_real, sizeof loc->root_real);
            }
        }
        for (int j = 0; j < s->nerr; j++) {
            if (s->err[j].path[0] != '/')
                die("error_page path must be absolute: %s", s->err[j].path);
        }
    }
}

/* ------------------------------------------------------------------ */
/* HTTP primitives                                                     */
/* ------------------------------------------------------------------ */

static const char *status_text(int code)
{
    switch (code) {
    case 200: return "OK";
    case 301: return "Moved Permanently";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 414: return "URI Too Long";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 505: return "HTTP Version Not Supported";
    default:  return "Error";
    }
}

static const char *mime_type(const char *path)
{
    static const struct { const char *ext, *type; } table[] = {
        { "html", "text/html; charset=utf-8" },
        { "htm",  "text/html; charset=utf-8" },
        { "css",  "text/css; charset=utf-8" },
        { "js",   "text/javascript; charset=utf-8" },
        { "mjs",  "text/javascript; charset=utf-8" },
        { "json", "application/json" },
        { "map",  "application/json" },
        { "txt",  "text/plain; charset=utf-8" },
        { "xml",  "application/xml" },
        { "svg",  "image/svg+xml" },
        { "png",  "image/png" },
        { "jpg",  "image/jpeg" },
        { "jpeg", "image/jpeg" },
        { "gif",  "image/gif" },
        { "webp", "image/webp" },
        { "ico",  "image/x-icon" },
        { "woff", "font/woff" },
        { "woff2","font/woff2" },
        { "wasm", "application/wasm" },
        { "pdf",  "application/pdf" },
        { "mp4",  "video/mp4" },
    };

    const char *dot = strrchr(path, '.');
    if (!dot || !dot[1])
        return "application/octet-stream";
    dot++;

    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++)
        if (strcasecmp(dot, table[i].ext) == 0)
            return table[i].type;
    return "application/octet-stream";
}

/* UTC civil-time conversion without strftime()/gmtime(): musl's
 * time-formatting path costs ~2.5 KB and pulls in timezone handling
 * we will never need. HTTP dates are always English and always GMT. */
typedef struct {
    int year, month, day, hour, minute, second, wday;
} utc_t;

static void utc_from_epoch(time_t t, utc_t *u)
{
    long days = (long)(t / 86400);
    long rem = (long)(t % 86400);
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    u->hour = (int)(rem / 3600);
    u->minute = (int)((rem % 3600) / 60);
    u->second = (int)(rem % 60);

    /* 1970-01-01 was a Thursday; 0 = Sunday. */
    u->wday = (int)((days + 4) % 7);
    if (u->wday < 0)
        u->wday += 7;

    /* Howard Hinnant's civil-from-days algorithm. */
    long z = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long doe = (unsigned long)(z - era * 146097);
    unsigned long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned long mp = (5 * doy + 2) / 153;
    unsigned long d = doy - (153 * mp + 2) / 5 + 1;
    unsigned long m = mp + (mp < 10 ? 3 : -9);

    u->year = (int)(y + (m <= 2));
    u->month = (int)m;
    u->day = (int)d;
}

static const char *const wday_name[7] =
    { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const mon_name[12] =
    { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static void num2(char *out, int v)
{
    out[0] = (char)('0' + v / 10);
    out[1] = (char)('0' + v % 10);
}

/* "Sun, 30 Nov 2026 18:04:05 GMT" */
static void http_date(time_t t, char *out, size_t n)
{
    utc_t u;
    utc_from_epoch(t, &u);
    if (n < 30) {
        if (n)
            out[0] = '\0';
        return;
    }
    char *p = out;
    memcpy(p, wday_name[u.wday], 3);          p += 3;
    *p++ = ','; *p++ = ' ';
    num2(p, u.day);                            p += 2;
    *p++ = ' ';
    memcpy(p, mon_name[u.month - 1], 3);      p += 3;
    *p++ = ' ';
    int y = u.year;
    p[0] = (char)('0' + (y / 1000) % 10);
    p[1] = (char)('0' + (y / 100) % 10);
    p[2] = (char)('0' + (y / 10) % 10);
    p[3] = (char)('0' + y % 10);
    p += 4;
    *p++ = ' ';
    num2(p, u.hour);                           p += 2;
    *p++ = ':';
    num2(p, u.minute);                         p += 2;
    *p++ = ':';
    num2(p, u.second);                         p += 2;
    memcpy(p, " GMT", 4);                      p += 4;
    *p = '\0';
}

/* "30/Nov/2026:18:04:05 +0000" */
static void log_stamp(time_t t, char *out, size_t n)
{
    utc_t u;
    utc_from_epoch(t, &u);
    if (n < 27) {
        if (n)
            out[0] = '\0';
        return;
    }
    char *p = out;
    num2(p, u.day);                            p += 2;
    *p++ = '/';
    memcpy(p, mon_name[u.month - 1], 3);       p += 3;
    *p++ = '/';
    int y = u.year;
    p[0] = (char)('0' + (y / 1000) % 10);
    p[1] = (char)('0' + (y / 100) % 10);
    p[2] = (char)('0' + (y / 10) % 10);
    p[3] = (char)('0' + y % 10);
    p += 4;
    *p++ = ':';
    num2(p, u.hour);                           p += 2;
    *p++ = ':';
    num2(p, u.minute);                         p += 2;
    *p++ = ':';
    num2(p, u.second);                         p += 2;
    memcpy(p, " +0000", 6);                    p += 6;
    *p = '\0';
}

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int send_file_body(int fd, int file_fd, size_t size)
{
#if defined(__linux__)
    off_t off = 0;
    while (size > 0) {
        ssize_t n = sendfile(fd, file_fd, &off, size);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        size -= (size_t)n;
    }
#else
    char buf[65536];
    off_t off = 0;
    while (size > 0) {
        size_t chunk = size < sizeof buf ? size : sizeof buf;
        ssize_t n = pread(file_fd, buf, chunk, off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            break;
        if (send_all(fd, buf, (size_t)n) != 0)
            return -1;
        off += n;
        size -= (size_t)n;
    }
#endif
    return 0;
}

/* ------------------------------------------------------------------ */
/* request parsing                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char method[8];
    char target[PATHLEN * 2];
    int  keep_alive;
    int  has_inm;
    char inm[256];
} request_t;

/*
 * Returns 0 on success, -1 on clean close, -2 on malformed request,
 * -3 when the header block is too large, -4 on an unsupported version.
 */
static int read_request(int fd, request_t *rq)
{
    char buf[MAX_HEADER + 1];
    size_t len = 0;

    memset(rq, 0, sizeof *rq);

    for (;;) {
        if (len >= MAX_HEADER)
            return -3;
        ssize_t n = recv(fd, buf + len, MAX_HEADER - len, 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return len == 0 ? -1 : -2;
        len += (size_t)n;
        buf[len] = '\0';
        if (strstr(buf, "\r\n\r\n") || strstr(buf, "\n\n"))
            break;
    }

    int saw_version_11 = 0;
    int conn_hdr = 0;   /* -1: close, 0: unset, 1: keep-alive */
    int first = 1;
    char *p = buf;

    while (p && *p) {
        char *e = strchr(p, '\n');
        if (e)
            *e = '\0';
        size_t ll = strlen(p);
        if (ll > 0 && p[ll - 1] == '\r')
            p[--ll] = '\0';
        if (ll == 0)
            break;

        if (first) {
            first = 0;
            char *method = p;
            char *sp1 = strchr(method, ' ');
            if (!sp1)
                return -2;
            *sp1 = '\0';
            char *target = sp1 + 1;
            while (*target == ' ')
                target++;
            char *sp2 = strchr(target, ' ');
            if (!sp2)
                return -2;
            *sp2 = '\0';
            char *version = sp2 + 1;
            while (*version == ' ')
                version++;

            size_t mlen = strlen(method);
            if (mlen == 0 || mlen >= sizeof rq->method)
                return -2;
            for (size_t i = 0; i < mlen; i++)
                if (method[i] < 'A' || method[i] > 'Z')
                    return -2;
            copy_str(rq->method, method, sizeof rq->method);

            if (strlen(target) >= sizeof rq->target)
                return -3;
            copy_str(rq->target, target, sizeof rq->target);
            if (rq->target[0] != '/')
                return -2;

            if (strcmp(version, "HTTP/1.1") == 0) {
                saw_version_11 = 1;
            } else if (strcmp(version, "HTTP/1.0") == 0) {
                saw_version_11 = 0;
            } else {
                return -4;
            }
        } else {
            char *colon = strchr(p, ':');
            if (!colon)
                return -2;
            *colon = '\0';
            char *name = p;
            char *value = colon + 1;
            trim(name);
            trim(value);

            if (ieq(name, "connection")) {
                if (strcasestr(value, "close"))
                    conn_hdr = -1;
                else if (strcasestr(value, "keep-alive"))
                    conn_hdr = 1;
            } else if (ieq(name, "if-none-match")) {
                rq->has_inm = 1;
                copy_str(rq->inm, value, sizeof rq->inm);
            }
        }

        p = e ? e + 1 : NULL;
    }

    if (first)
        return -2;

    if (conn_hdr == 0)
        rq->keep_alive = saw_version_11;
    else
        rq->keep_alive = conn_hdr > 0;

    return 0;
}

/* ------------------------------------------------------------------ */
/* path resolution                                                     */
/* ------------------------------------------------------------------ */

static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int url_decode(const char *in, char *out, size_t outsz)
{
    size_t o = 0;
    for (const char *p = in; *p; p++) {
        if (*p == '?')
            break;
        unsigned char c = (unsigned char)*p;
        if (c == '%') {
            int hi = hexval(p[1]);
            int lo = p[1] ? hexval(p[2]) : -1;
            if (hi < 0 || lo < 0)
                return -1;
            c = (unsigned char)((hi << 4) | lo);
            p += 2;
            if (c == '\0')
                return -1;
        }
        if (c < 0x20 || c == 0x7f)
            return -1;
        if (o + 1 >= outsz)
            return -1;
        out[o++] = (char)c;
    }
    out[o] = '\0';
    return 0;
}

static int has_dotdot(const char *p)
{
    while (*p) {
        while (*p == '/')
            p++;
        const char *seg = p;
        while (*p && *p != '/')
            p++;
        if (p - seg == 2 && seg[0] == '.' && seg[1] == '.')
            return 1;
    }
    return 0;
}

/*
 * Returns 200 with `out` set to the resolved file, 301 with `redir` set,
 * or an error status.
 */
static int resolve_path(const server_t *s, const char *target,
                        char *out, size_t outsz,
                        char *redir, size_t redsz)
{
    char dec[PATHLEN * 2];
    if (url_decode(target, dec, sizeof dec) != 0)
        return 400;

    size_t dl = strlen(dec);
    if (dl == 0 || dec[0] != '/')
        return 400;
    if (has_dotdot(dec))
        return 403;

    const char *root = s->root;
    const char *root_real = s->root_real;
    size_t best = 0;
    for (int i = 0; i < s->nloc; i++) {
        size_t lp = strlen(s->loc[i].prefix);
        if (strncmp(dec, s->loc[i].prefix, lp) == 0 && lp >= best) {
            best = lp;
            root = s->loc[i].root;
            root_real = s->loc[i].root_real;
        }
    }

    int want_dir = dec[dl - 1] == '/';
    int n = snprintf(out, outsz, "%s%s", root, dec);
    if (n < 0 || (size_t)n >= outsz)
        return 414;

    struct stat st;
    if (stat(out, &st) != 0)
        return errno == EACCES ? 403 : 404;

    if (S_ISDIR(st.st_mode)) {
        if (!want_dir) {
            size_t q = strcspn(target, "?");
            if (q + 2 > redsz)
                return 414;
            memcpy(redir, target, q);
            redir[q] = '/';
            redir[q + 1] = '\0';
            return 301;
        }
        size_t cur = strlen(out);
        n = snprintf(out + cur, outsz - cur, "%s", s->index);
        if (n < 0 || (size_t)n >= outsz - cur)
            return 414;
        if (stat(out, &st) != 0)
            return 403;
        if (!S_ISREG(st.st_mode))
            return 403;
    } else if (!S_ISREG(st.st_mode)) {
        return 403;
    }

    char real[PATHLEN * 2];
    if (!realpath(out, real))
        return errno == EACCES ? 403 : 404;

    size_t rl = strlen(root_real);
    if (strncmp(real, root_real, rl) != 0 || (real[rl] != '/' && real[rl] != '\0'))
        return 403;
    if (strlen(real) >= outsz)
        return 414;
    strcpy(out, real);
    return 200;
}

/* ------------------------------------------------------------------ */
/* responses                                                           */
/* ------------------------------------------------------------------ */

static size_t send_error(int fd, int code, const server_t *s,
                         const request_t *rq, int head)
{
    const char *msg = status_text(code);
    const char *conn = (rq && rq->keep_alive) ? "keep-alive" : "close";
    char date[64];
    http_date(time(NULL), date, sizeof date);

    if (s) {
        for (int i = 0; i < s->nerr; i++) {
            if (s->err[i].code != code)
                continue;

            char path[PATHLEN * 2];
            snprintf(path, sizeof path, "%s%s", s->root_real, s->err[i].path);

            int f = open(path, O_RDONLY | O_CLOEXEC);
            if (f < 0)
                break;
            struct stat st;
            if (fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
                close(f);
                break;
            }

            char hdr[512];
            int n = snprintf(hdr, sizeof hdr,
                "HTTP/1.1 %d %s\r\n"
                "Server: tinyweb/" TINYWEB_VERSION "\r\n"
                "Date: %s\r\n"
                "Content-Type: text/html; charset=utf-8\r\n"
                "Content-Length: %zu\r\n"
                "Connection: %s\r\n\r\n",
                code, msg, date, (size_t)st.st_size, conn);

            if (n > 0 && (size_t)n < sizeof hdr && send_all(fd, hdr, (size_t)n) == 0 && !head)
                send_file_body(fd, f, (size_t)st.st_size);
            close(f);
            return head ? 0 : (size_t)st.st_size;
        }
    }

    char body[512];
    int bl = snprintf(body, sizeof body,
        "<!doctype html>\n<meta charset=\"utf-8\">\n<title>%d %s</title>\n"
        "<h1>%d %s</h1>\n<hr>\n<p>tinyweb " TINYWEB_VERSION "</p>\n",
        code, msg, code, msg);
    if (bl < 0)
        return 0;

    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 %d %s\r\n"
        "Server: tinyweb/" TINYWEB_VERSION "\r\n"
        "Date: %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "%s"
        "Connection: %s\r\n\r\n",
        code, msg, date, bl,
        code == 405 ? "Allow: GET, HEAD\r\n" : "",
        conn);

    if (n > 0 && (size_t)n < sizeof hdr && send_all(fd, hdr, (size_t)n) == 0 && !head)
        send_all(fd, body, (size_t)bl);
    return head ? 0 : (size_t)bl;
}

static size_t send_redirect(int fd, const char *location, const request_t *rq)
{
    const char *conn = rq->keep_alive ? "keep-alive" : "close";
    char date[64];
    http_date(time(NULL), date, sizeof date);

    char body[256];
    int bl = snprintf(body, sizeof body,
        "<!doctype html>\n<title>301 Moved Permanently</title>\n"
        "<h1>301 Moved Permanently</h1>\n<p><a href=\"%s\">%s</a></p>\n",
        location, location);
    if (bl < 0)
        return 0;

    char hdr[768];
    int n = snprintf(hdr, sizeof hdr,
        "HTTP/1.1 301 Moved Permanently\r\n"
        "Server: tinyweb/" TINYWEB_VERSION "\r\n"
        "Date: %s\r\n"
        "Location: %s\r\n"
        "Content-Type: text/html; charset=utf-8\r\n"
        "Content-Length: %d\r\n"
        "Connection: %s\r\n\r\n",
        date, location, bl, conn);

    if (n > 0 && (size_t)n < sizeof hdr && send_all(fd, hdr, (size_t)n) == 0 &&
        strcmp(rq->method, "HEAD") != 0)
        send_all(fd, body, (size_t)bl);
    return strcmp(rq->method, "HEAD") == 0 ? 0 : (size_t)bl;
}

static int serve_file(int fd, const server_t *s, const request_t *rq,
                      const char *path, int head, size_t *out_bytes)
{
    *out_bytes = 0;
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) {
        int code = errno == EACCES ? 403 : 404;
        *out_bytes = send_error(fd, code, s, rq, head);
        return code;
    }

    struct stat st;
    if (fstat(f, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(f);
        *out_bytes = send_error(fd, 403, s, rq, head);
        return 403;
    }

    char etag[64];
    snprintf(etag, sizeof etag, "\"%lx-%lx\"",
             (unsigned long)st.st_mtime, (unsigned long)st.st_size);

    int not_modified = 0;
    if (rq->has_inm) {
        const char *inm = rq->inm;
        if (inm[0] == 'W' && inm[1] == '/')
            inm += 2;
        char clean[256];
        copy_str(clean, inm, sizeof clean);
        char *comma = strchr(clean, ',');
        if (comma)
            *comma = '\0';
        trim(clean);
        if (strcmp(clean, etag) == 0)
            not_modified = 1;
    }

    char date[64], lastmod[64];
    http_date(time(NULL), date, sizeof date);
    http_date(st.st_mtime, lastmod, sizeof lastmod);
    const char *conn = rq->keep_alive ? "keep-alive" : "close";

    char hdr[1024];
    int n;
    if (not_modified) {
        n = snprintf(hdr, sizeof hdr,
            "HTTP/1.1 304 Not Modified\r\n"
            "Server: tinyweb/" TINYWEB_VERSION "\r\n"
            "Date: %s\r\n"
            "ETag: %s\r\n"
            "Connection: %s\r\n\r\n",
            date, etag, conn);
    } else {
        n = snprintf(hdr, sizeof hdr,
            "HTTP/1.1 200 OK\r\n"
            "Server: tinyweb/" TINYWEB_VERSION "\r\n"
            "Date: %s\r\n"
            "Content-Type: %s\r\n"
            "Content-Length: %zu\r\n"
            "Last-Modified: %s\r\n"
            "ETag: %s\r\n"
            "Connection: %s\r\n\r\n",
            date, mime_type(path), (size_t)st.st_size, lastmod, etag, conn);
    }

    if (n < 0 || (size_t)n >= sizeof hdr) {
        close(f);
        return 500;
    }
    if (send_all(fd, hdr, (size_t)n) != 0) {
        close(f);
        return 499;
    }

    if (not_modified) {
        close(f);
        return 304;
    }

    if (!head)
        send_file_body(fd, f, (size_t)st.st_size);
    close(f);
    *out_bytes = head ? 0 : (size_t)st.st_size;
    return 200;
}

static int serve(int fd, const server_t *s, const request_t *rq, size_t *out_bytes)
{
    int head = strcmp(rq->method, "HEAD") == 0;
    *out_bytes = 0;

    if (strcmp(rq->method, "GET") != 0 && !head) {
        *out_bytes = send_error(fd, 405, s, rq, 0);
        return 405;
    }

    char path[PATHLEN * 2];
    char redir[PATHLEN * 2];
    int code = resolve_path(s, rq->target, path, sizeof path, redir, sizeof redir);

    if (code == 301) {
        *out_bytes = send_redirect(fd, redir, rq);
        return 301;
    }
    if (code != 200) {
        *out_bytes = send_error(fd, code, s, rq, head);
        return code;
    }
    return serve_file(fd, s, rq, path, head, out_bytes);
}

/* ------------------------------------------------------------------ */
/* connection handling                                                 */
/* ------------------------------------------------------------------ */

static void log_access(const char *peer, const request_t *rq, int code, size_t bytes)
{
    char stamp[32];
    log_stamp(time(NULL), stamp, sizeof stamp);

    char line[512];
    int n = snprintf(line, sizeof line, "%s - - [%s] \"%s %s HTTP/1.1\" %d %zu\n",
                     peer, stamp, rq->method, rq->target, code, bytes);
    if (n > 0)
        (void)!write(STDOUT_FILENO, line,
                     (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

static void handle_conn(int fd, const server_t *s, const char *peer)
{
    struct timeval rtv = { 5, 0 };
    struct timeval stv = { 30, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof rtv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof stv);

    for (int i = 0; i < MAX_REQUESTS; i++) {
        request_t rq;
        int rc = read_request(fd, &rq);

        if (rc == -1)
            return;
        if (rc == -2) {
            send_error(fd, 400, s, NULL, 0);
            log_access(peer, &rq, 400, 0);
            return;
        }
        if (rc == -3) {
            send_error(fd, 431, s, NULL, 0);
            return;
        }
        if (rc == -4) {
            send_error(fd, 505, s, NULL, 0);
            return;
        }

        size_t bytes = 0;
        int code = serve(fd, s, &rq, &bytes);
        log_access(peer, &rq, code, bytes);
        if (!rq.keep_alive)
            return;
    }
}

static void worker_loop(const config_t *cfg, const int *fds)
{
    fd_set base;
    FD_ZERO(&base);

    int maxfd = -1;
    for (int i = 0; i < cfg->nsrv; i++) {
        FD_SET(fds[i], &base);
        if (fds[i] > maxfd)
            maxfd = fds[i];
    }

    for (;;) {
        fd_set ready = base;
        int n = select(maxfd + 1, &ready, NULL, NULL, NULL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            _exit(1);
        }

        for (int i = 0; i < cfg->nsrv; i++) {
            if (!FD_ISSET(fds[i], &ready))
                continue;

            struct sockaddr_storage ss;
            socklen_t slen = sizeof ss;
            int c = accept(fds[i], (struct sockaddr *)&ss, &slen);
            if (c < 0)
                continue;

            char peer[64] = "?";
            if (ss.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr,
                          peer, sizeof peer);
            } else if (ss.ss_family == AF_INET6) {
                struct in6_addr *a6 = &((struct sockaddr_in6 *)&ss)->sin6_addr;
                if (IN6_IS_ADDR_V4MAPPED(a6))
                    inet_ntop(AF_INET, &a6->s6_addr[12], peer, sizeof peer);
                else
                    inet_ntop(AF_INET6, a6, peer, sizeof peer);
            }

            int one = 1;
            setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

            handle_conn(c, &cfg->srv[i], peer);
            close(c);
        }
    }
}

/* ------------------------------------------------------------------ */
/* listening socket                                                    */
/* ------------------------------------------------------------------ */

static int open_listener(int port)
{
    int one = 1;
    int zero = 0;
    int fd;

    fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        a6.sin6_port = htons((uint16_t)port);

        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);

        if (bind(fd, (struct sockaddr *)&a6, sizeof a6) == 0 && listen(fd, 128) == 0)
            return fd;
        close(fd);
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        die("socket: %s", errno_str(errno));

    struct sockaddr_in a4;
    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    a4.sin_port = htons((uint16_t)port);

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    if (bind(fd, (struct sockaddr *)&a4, sizeof a4) != 0)
        die("bind port %d: %s", port, errno_str(errno));
    if (listen(fd, 128) != 0)
        die("listen port %d: %s", port, errno_str(errno));
    return fd;
}

/* ------------------------------------------------------------------ */
/* healthcheck                                                         */
/* ------------------------------------------------------------------ */

static int healthcheck(const char *conf)
{
    config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.workers = 1;
    parse_config(&cfg, conf);
    if (cfg.nsrv == 0)
        return 1;

    int port = cfg.srv[0].port;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return 1;

    struct timeval tv = { 3, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in a4;
    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_port = htons((uint16_t)port);
    a4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&a4, sizeof a4) != 0) {
        close(fd);
        return 1;
    }

    const char *req = "GET / HTTP/1.0\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    if (send_all(fd, req, strlen(req)) != 0) {
        close(fd);
        return 1;
    }

    char buf[64];
    ssize_t n = recv(fd, buf, sizeof buf - 1, 0);
    close(fd);
    if (n < 12)
        return 1;
    buf[n] = '\0';

    return strncmp(buf, "HTTP/1.", 7) == 0 && buf[9] == '2' ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* startup                                                             */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_quit;
static pid_t g_workers[MAX_WORKERS];
static int g_nworkers;

/*
 * Signal workers individually. kill(0, ...) would signal this process's
 * *process group*, which includes whatever shell or supervisor started
 * this binary — it would take the caller down with it.
 */
static void parent_on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
    for (int i = 0; i < g_nworkers; i++)
        if (g_workers[i] > 0)
            kill(g_workers[i], SIGTERM);
    _exit(0);
}

static void usage(void)
{
    say("tinyweb " TINYWEB_VERSION " — a very small static file server\n\n"
        "usage: tinyweb [config]\n"
        "       tinyweb --healthcheck [config]\n"
        "       tinyweb --version | --help\n\n"
        "default config: " DEFAULT_CONF "\n");
}

int main(int argc, char **argv)
{
    if (argc > 1 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
        usage();
        return 0;
    }
    if (argc > 1 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
        say("tinyweb " TINYWEB_VERSION "\n");
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "--healthcheck") == 0)
        return healthcheck(argc > 2 ? argv[2] : DEFAULT_CONF);

    const char *conf = argc > 1 ? argv[1] : DEFAULT_CONF;

    signal(SIGPIPE, SIG_IGN);

    config_t cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.workers = 2;

    parse_config(&cfg, conf);
    check_config(&cfg);

    int fds[MAX_SERVERS];
    for (int i = 0; i < cfg.nsrv; i++) {
        fds[i] = open_listener(cfg.srv[i].port);
        say("tinyweb %s: listening on :%d, root %s, %d worker(s)\n",
            TINYWEB_VERSION, cfg.srv[i].port, cfg.srv[i].root_real, cfg.workers);
    }

    for (int w = 0; w < cfg.workers; w++) {
        pid_t pid = fork();
        if (pid < 0)
            die("fork: %s", errno_str(errno));
        if (pid == 0) {
            worker_loop(&cfg, fds);
            _exit(0);
        }
        g_workers[g_nworkers++] = pid;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = parent_on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    for (;;) {
        int status;
        pid_t pid = wait(&status);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (g_quit)
            break;

        int slot = -1;
        for (int i = 0; i < g_nworkers; i++) {
            if (g_workers[i] == pid) {
                g_workers[i] = 0;
                slot = i;
                break;
            }
        }

        pid = fork();
        if (pid < 0) {
            warnf("cannot respawn worker: %s", errno_str(errno));
            continue;
        }
        if (pid == 0) {
            worker_loop(&cfg, fds);
            _exit(0);
        }
        if (slot >= 0)
            g_workers[slot] = pid;
    }
    return 0;
}

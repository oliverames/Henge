/* The folder and clipboard a virtual Mac shares with the device it runs on.

   The folder is a small WebDAV server, because macOS has a WebDAV client built in, so it mounts like any
   network drive with nothing to install for that part. The network hands each connection the guest makes to
   10.0.2.4:80 to a Unix socket in the app's own storage: no TCP port is open, so other apps can't reach this.

   /.henge/ is not part of the folder. It has the clipboard, where the helper inside macOS (tools/henge-agent.m)
   waits for the device's clipboard and sends the guest's, and what it takes to install that helper.

   Requests reach only what is in the folder. A symbolic link in it works as long as it leads somewhere inside; one
   that leads out can be renamed or deleted, but not followed.

   Locks are accepted but not enforced: macOS only writes to a server that offers them, and there is one client. */
#include "share.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <removefile.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define HEAD_MAX (32 * 1024)
#define SMALL_BODY_MAX (16 * 1024 * 1024) /* a clipboard, or a request's XML */
#define TEMP_PREFIX ".henge-put-"
#define LISTING_PIECE (256 * 1024) /* a longer listing goes out in chunks of this */
/* Folders within folders in one COPY, which a mounted folder does not use (macOS reads and writes instead). Each level
   holds two descriptors, of the 256 an app has. */
#define COPY_DEPTH 32

/* At once: well above what macOS uses, a few for the mounted folder and two for the helper. */
#define CONNS_MAX 32
/* With every place taken, a connection that has waited this long for the guest makes room for a new one. */
#ifndef HV_SHARE_QUIET_SECONDS
#define HV_SHARE_QUIET_SECONDS 60
#endif

static char root[PATH_MAX];
static char agent_path[PATH_MAX];

/* ---- the clipboard ---- */

static pthread_mutex_t clip_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clip_cond = PTHREAD_COND_INITIALIZER;
static char *device_clip; /* the device's, for the guest */
static unsigned long device_seq;
static char *guest_clip; /* the guest's, until the device takes it */
static time_t agent_seen;

void hv_share_set_clipboard(const char *text) {
    pthread_mutex_lock(&clip_mu);
    free(device_clip);
    device_clip = strdup(text);
    device_seq++;
    pthread_cond_broadcast(&clip_cond);
    pthread_mutex_unlock(&clip_mu);
}

char *hv_share_take_clipboard(void) {
    pthread_mutex_lock(&clip_mu);
    char *text = guest_clip;
    guest_clip = NULL;
    pthread_mutex_unlock(&clip_mu);
    return text;
}

long hv_share_agent_seen(void) {
    pthread_mutex_lock(&clip_mu);
    long ago = agent_seen ? (long)(time(NULL) - agent_seen) : -1;
    pthread_mutex_unlock(&clip_mu);
    return ago;
}

/* ---- connections ---- */

typedef struct Conn {
    int fd;
    char buf[64 * 1024]; /* read ahead */
    size_t at, have;
    _Atomic uint64_t waiting; /* since when it has waited for the guest, or 0 */
} Conn;

typedef struct Request {
    char method[16];
    char target[HEAD_MAX]; /* as sent, without the query */
    char path[PATH_MAX];   /* decoded */
    char query[128];
    char destination[PATH_MAX]; /* decoded path */
    char if_header[256];
    long long length;
    int chunked, expect_continue, close, http10, overwrite, depth;
    long long range_from, range_to; /* -1: none */
    long chunk_left;
    int body_done;
} Request;

static pthread_mutex_t conns_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t conns_cond = PTHREAD_COND_INITIALIZER; /* a place is free, or the clipboard body is done */
static Conn *conns[CONNS_MAX];
static Conn *clip_conn; /* the one sending a clipboard: a body kept in memory, so one at a time */

static uint64_t uptime_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int conn_place(Conn *c) {
    for (int i = 0; i < CONNS_MAX; i++)
        if (!conns[i]) {
            conns[i] = c;
            return 0;
        }
    return -1;
}

/* Gives a connection one of the places, or returns -1. */
static int conn_enter(Conn *c) {
    pthread_mutex_lock(&conns_mu);
    int rc = conn_place(c);
    if (rc != 0) {
        Conn *quiet = NULL;
        uint64_t since = 0, now = uptime_ns();
        for (int i = 0; i < CONNS_MAX; i++) {
            uint64_t w = conns[i]->waiting;
            if (w && (!quiet || w < since)) quiet = conns[i], since = w;
        }
        if (quiet && now > since && now - since >= HV_SHARE_QUIET_SECONDS * 1000000000ull) {
            shutdown(quiet->fd, SHUT_RDWR);
            struct timespec second = {.tv_sec = 1};
            while ((rc = conn_place(c)) != 0 && pthread_cond_timedwait_relative_np(&conns_cond, &conns_mu, &second) == 0) {}
        }
    }
    pthread_mutex_unlock(&conns_mu);
    return rc;
}

static void conn_leave(Conn *c) {
    pthread_mutex_lock(&conns_mu);
    for (int i = 0; i < CONNS_MAX; i++)
        if (conns[i] == c) conns[i] = NULL;
    close(c->fd); /* under the lock: nobody shuts down a number that is someone else's by now */
    pthread_cond_broadcast(&conns_cond);
    pthread_mutex_unlock(&conns_mu);
}

/* The newest clipboard is the one that counts: one still arriving on another connection ends. */
static void clip_enter(Conn *c) {
    pthread_mutex_lock(&conns_mu);
    while (clip_conn) {
        shutdown(clip_conn->fd, SHUT_RDWR);
        pthread_cond_wait(&conns_cond, &conns_mu);
    }
    clip_conn = c;
    pthread_mutex_unlock(&conns_mu);
}

static void clip_leave(void) {
    pthread_mutex_lock(&conns_mu);
    clip_conn = NULL;
    pthread_cond_broadcast(&conns_cond);
    pthread_mutex_unlock(&conns_mu);
}

/* A growing string for XML. */
typedef struct Text {
    char *s;
    size_t len, cap;
    int failed; /* out of memory: what it has is not whole */
} Text;

static void add(Text *t, const char *s, size_t n) {
    if (t->failed) return;
    if (t->len + n + 1 > t->cap) {
        size_t cap = (t->len + n + 1) * 2;
        char *grown = realloc(t->s, cap);
        if (!grown) {
            t->failed = 1;
            return;
        }
        t->s = grown, t->cap = cap;
    }
    memcpy(t->s + t->len, s, n);
    t->len += n;
    t->s[t->len] = 0;
}

static void adds(Text *t, const char *s) { add(t, s, strlen(s)); }

static void addf(Text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void addf(Text *t, const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) add(t, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

static void add_xml(Text *t, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': adds(t, "&amp;"); break;
        case '<': adds(t, "&lt;"); break;
        case '>': adds(t, "&gt;"); break;
        case '"': adds(t, "&quot;"); break;
        default: add(t, s, 1);
        }
    }
}

static void add_url(Text *t, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-._~/", c)) add(t, s, 1);
        else addf(t, "%%%02X", c);
    }
}

static int send_all(Conn *c, const void *p, size_t n) {
    const char *at = p;
    while (n) {
        c->waiting = uptime_ns();
        ssize_t w = send(c->fd, at, n, 0);
        int e = errno;
        c->waiting = 0;
        if (w < 0 && e == EINTR) continue;
        if (w <= 0) return -1;
        at += w, n -= (size_t)w;
    }
    return 0;
}

static ssize_t conn_read(Conn *c, void *out, size_t n) {
    if (c->at < c->have) {
        size_t take = c->have - c->at < n ? c->have - c->at : n;
        memcpy(out, c->buf + c->at, take);
        c->at += take;
        return (ssize_t)take;
    }
    for (;;) {
        c->waiting = uptime_ns();
        ssize_t r = recv(c->fd, out, n, 0);
        int e = errno;
        c->waiting = 0;
        if (r < 0 && e == EINTR) continue;
        return r;
    }
}

/* A line of a chunked body's framing. */
static int conn_line(Conn *c, char *line, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char ch;
        if (conn_read(c, &ch, 1) != 1) return -1;
        if (ch == '\n') {
            if (n && line[n - 1] == '\r') n--;
            line[n] = 0;
            return 0;
        }
        line[n++] = ch;
    }
    return -1;
}

/* The next piece of the request's body: >0 bytes, 0 at its end, <0 if the connection broke. */
static ssize_t body_read(Conn *c, Request *r, void *out, size_t n) {
    if (r->body_done) return 0;
    if (r->chunked) {
        if (r->chunk_left == 0) {
            char line[64];
            if (conn_line(c, line, sizeof line) != 0) return -1;
            if (!line[0] && conn_line(c, line, sizeof line) != 0) return -1; /* the CRLF ending the last chunk */
            r->chunk_left = strtol(line, NULL, 16);
            if (r->chunk_left < 0) return -1;
            if (r->chunk_left == 0) {
                while (conn_line(c, line, sizeof line) == 0 && line[0]) {} /* trailers */
                r->body_done = 1;
                return 0;
            }
        }
        size_t take = (size_t)r->chunk_left < n ? (size_t)r->chunk_left : n;
        ssize_t got = conn_read(c, out, take);
        if (got <= 0) return -1;
        r->chunk_left -= got;
        return got;
    }
    if (r->length <= 0) {
        r->body_done = 1;
        return 0;
    }
    size_t take = (unsigned long long)r->length < n ? (size_t)r->length : n;
    ssize_t got = conn_read(c, out, take);
    if (got <= 0) return -1;
    r->length -= got;
    return got;
}

static void body_ready(Conn *c, Request *r) {
    if (r->expect_continue) {
        r->expect_continue = 0;
        static const char go[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(c, go, sizeof go - 1);
    }
}

/* Reads what is left of a body, so the connection can carry on. Returns -1 if it can't. */
static int body_discard(Conn *c, Request *r) {
    char junk[8192];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, junk, sizeof junk);
        if (got == 0) return 0;
        if (got < 0) return -1;
    }
}

static char *body_small(Conn *c, Request *r, size_t *len) {
    Text t = {0};
    char piece[16384];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, piece, sizeof piece);
        if (got < 0 || t.len + (size_t)got > SMALL_BODY_MAX) {
            free(t.s);
            return NULL;
        }
        if (got == 0) break;
        add(&t, piece, (size_t)got);
    }
    add(&t, "", 0);
    if (t.failed) {
        free(t.s);
        return NULL;
    }
    *len = t.len;
    return t.s;
}

static int respond(Conn *c, Request *r, int status, const char *reason, const char *headers, const char *body, size_t len) {
    char head[2048];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nServer: Henge\r\nContent-Length: %zu\r\n%s%s\r\n", status, reason, len,
                     headers ? headers : "", r->close ? "Connection: close\r\n" : "");
    if (send_all(c, head, (size_t)n) != 0) return -1;
    return (body && len && strcmp(r->method, "HEAD") != 0) ? send_all(c, body, len) : 0;
}

static int respond_empty(Conn *c, Request *r, int status, const char *reason) {
    return respond(c, r, status, reason, NULL, NULL, 0);
}

/* ---- paths ---- */

static int hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decodes a URL path, makes one name of each place ("//a" and "/./a" are "/a"), and refuses any path that
   could leave the folder. */
static int decode_path(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            int a = hex(p[1]), b = a < 0 ? -1 : hex(p[2]);
            if (a < 0 || b < 0) return -1;
            c = a * 16 + b;
            p += 2;
            if (c == 0) return -1;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = (char)c;
    }
    out[n] = 0;
    if (out[0] != '/') return -1;
    char *to = out;
    for (const char *s = out; s; ) {
        const char *part = s + 1, *end = strchr(part, '/');
        size_t len = end ? (size_t)(end - part) : strlen(part);
        if (len == 2 && part[0] == '.' && part[1] == '.') return -1;
        if (len && !(len == 1 && part[0] == '.')) {
            *to++ = '/';
            memmove(to, part, len);
            to += len;
            if (end && !end[1]) *to++ = '/'; /* a folder's trailing slash stays */
        }
        s = end;
    }
    if (to == out) *to++ = '/';
    *to = 0;
    return 0;
}

#define DIR_FLAGS (O_SEARCH | O_CLOEXEC)

/* Where a path (from the folder, without the leading slash) leads through its links, as a path without any: only if
   that is inside the folder. */
static int resolve_inside(const char *rel, char *out, size_t cap) {
    char full[PATH_MAX], real[PATH_MAX];
    if (snprintf(full, sizeof full, "%s/%s", root, rel) >= (int)sizeof full) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (!realpath(full, real)) return -1;
    size_t n = strcmp(root, "/") == 0 ? 0 : strlen(root);
    if (strncmp(real, root, n) != 0 || (real[n] && real[n] != '/')) {
        errno = EACCES;
        return -1;
    }
    const char *in = real[n] ? real + n + 1 : "";
    snprintf(out, cap, "%s", *in ? in : ".");
    return 0;
}

/* Opens something in the folder. The system refuses every link on the way (O_NOFOLLOW_ANY), so whatever changes
   meanwhile, what this opens is inside. A link that leads inside is resolved first. */
static int open_inside(const char *rel, int flags) {
    char real[PATH_MAX];
    int top = open(root, DIR_FLAGS);
    if (top < 0) return -1;
    int fd = openat(top, rel, flags | O_NOFOLLOW_ANY);
    if (fd < 0 && errno == ELOOP && resolve_inside(rel, real, sizeof real) == 0) fd = openat(top, real, flags | O_NOFOLLOW_ANY);
    int e = errno;
    close(top);
    errno = e;
    return fd;
}

/* A name in an open directory of the folder: what every change is made through. */
typedef struct Place {
    int dir;
    char name[PATH_MAX]; /* "." for the folder itself */
} Place;

/* 0 with the place, for close(p->dir), or -1 with errno. The name need not exist. With `follow`, a link there is
   replaced by what it leads to; without, the place is the link itself. */
static int find_place(const char *path, int follow, Place *p) {
    char rel[PATH_MAX];
    snprintf(rel, sizeof rel, "%s", path + (path[0] == '/'));
    size_t n = strlen(rel);
    if (n && rel[n - 1] == '/') rel[--n] = 0;
    char *slash = strrchr(rel, '/');
    snprintf(p->name, sizeof p->name, "%s", slash ? slash + 1 : n ? rel : ".");
    if (slash) *slash = 0;
    p->dir = open_inside(slash ? rel : ".", DIR_FLAGS);
    if (p->dir < 0) return -1;
    struct stat st;
    if (!follow || fstatat(p->dir, p->name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISLNK(st.st_mode)) return 0;
    close(p->dir);
    if (slash) *slash = '/';
    char real[PATH_MAX];
    return resolve_inside(rel, real, sizeof real) == 0 ? find_place(real, 0, p) : -1;
}

static int place_stat(const Place *p, struct stat *st) { return fstatat(p->dir, p->name, st, AT_SYMLINK_NOFOLLOW); }

/* A name no listing shows and no client knows. */
static void temp_name(char out[64]) {
    unsigned long long r[2];
    arc4random_buf(r, sizeof r);
    snprintf(out, 64, TEMP_PREFIX "%016llx%016llx", r[0], r[1]);
}

/* Gives something put aside its name back, without replacing what has that name by now: then it stays beside it, under
   a name that listings show. */
static void put_back(int dir, const char *aside, const char *name) {
    struct stat st;
    if (renameatx_np(dir, aside, dir, name, RENAME_EXCL) == 0) return;
    /* exFAT and MS-DOS volumes can't rename that way. */
    if ((errno == ENOTSUP || errno == EINVAL) && fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0 && errno == ENOENT &&
        renameat(dir, aside, dir, name) == 0)
        return;
    char beside[PATH_MAX + 32];
    uint32_t n = arc4random();
    snprintf(beside, sizeof beside, "%s.old-%08x", name, n);
    if (renameat(dir, aside, dir, beside) == 0) return;
    snprintf(beside, sizeof beside, "old-%08x", n); /* that was too long for a name */
    renameat(dir, aside, dir, beside);
}

/* Links are removed, not followed. A folder is first renamed to a temporary name, so nothing can be moved into it
   while it is emptied. */
static int remove_entry(int dir, const char *name) {
    struct stat st;
    if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlinkat(dir, name, 0);
    char temp[64];
    temp_name(temp);
    if (renameat(dir, name, dir, temp) != 0) return -1;
    if (removefileat(dir, temp, NULL, REMOVEFILE_RECURSIVE) == 0) return 0;
    int e = errno;
    put_back(dir, temp, name); /* what is left of it */
    errno = e;
    return -1;
}

static int same_file(const struct stat *a, const struct stat *b) { return a->st_dev == b->st_dev && a->st_ino == b->st_ino; }

/* Is the open directory `dir` the folder `top`, or somewhere below it? */
static int is_below(int dir, const struct stat *top) {
    struct stat st, base, last = {0};
    int fd = openat(dir, ".", DIR_FLAGS), below = 0;
    if (stat(root, &base) != 0) base = (struct stat){0};
    while (fd >= 0 && fstat(fd, &st) == 0) {
        if ((below = same_file(&st, top)) || same_file(&st, &base) || same_file(&st, &last)) break;
        last = st;
        int up = openat(fd, "..", DIR_FLAGS);
        close(fd);
        fd = up;
    }
    if (fd >= 0) close(fd);
    return below;
}

/* The file a link in a folder being copied leads to, open, if it is inside; or -1. */
static __attribute__((noinline)) int open_linked_file(int dir, const char *name) {
    char at[PATH_MAX], rel[PATH_MAX];
    size_t n = strcmp(root, "/") == 0 ? 0 : strlen(root);
    if (fcntl(dir, F_GETPATH, at) != 0 || strncmp(at, root, n) != 0 || (at[n] && at[n] != '/')) return -1;
    if (snprintf(rel, sizeof rel, "%s%s%s", at[n] ? at + n + 1 : "", at[n] && at[n + 1] ? "/" : "", name) >= (int)sizeof rel) return -1;
    struct stat st;
    Place p;
    if (find_place(rel, 1, &p) != 0) return -1;
    int fd = place_stat(&p, &st) == 0 && S_ISREG(st.st_mode) ? openat(p.dir, p.name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
    close(p.dir);
    return fd;
}

static int copy_file(int from, int dir, const char *name) {
    int to = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (to < 0) return -1;
    int rc = fcopyfile(from, to, NULL, COPYFILE_ALL), e = errno;
    close(to);
    errno = e;
    return rc;
}

static __attribute__((noinline)) int copy_link(int from, const char *name, int dir, const char *new_name) {
    char target[PATH_MAX];
    ssize_t n = readlinkat(from, name, target, sizeof target - 1);
    if (n < 0) return -1;
    target[n] = 0;
    return symlinkat(target, dir, new_name);
}

/* Copies through open directories, never through a path. A link to a file inside the folder becomes a copy of the
   file; any other link stays a link. The two above keep their path buffers off this one's stack, which is COPY_DEPTH deep.
   EEXIST means that new_name itself was taken. */
static int copy_entry(int from, const char *name, int dir, const char *new_name, int depth) {
    struct stat st;
    if (fstatat(from, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
    int rc, e;
    if (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode)) {
        int fd = S_ISLNK(st.st_mode) ? open_linked_file(from, name) : openat(from, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return S_ISLNK(st.st_mode) ? copy_link(from, name, dir, new_name) : -1;
        rc = copy_file(fd, dir, new_name), e = errno;
        close(fd);
        errno = e;
        return rc;
    }
    if (!S_ISDIR(st.st_mode)) { /* a pipe or a socket: nothing to copy */
        errno = ENOTSUP;
        return depth ? 0 : -1;
    }
    if (depth >= COPY_DEPTH) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int in = openat(from, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (in < 0) return -1;
    DIR *d = fdopendir(in);
    if (!d) {
        e = errno;
        close(in);
        errno = e;
        return -1;
    }
    rc = mkdirat(dir, new_name, 0700);
    int out = rc == 0 ? openat(dir, new_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    if (out < 0) rc = -1;
    while (rc == 0) {
        errno = 0;
        struct dirent *entry = readdir(d);
        if (!entry) {
            if (errno) rc = -1;
            break;
        }
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) rc = copy_entry(in, entry->d_name, out, entry->d_name, depth + 1);
    }
    if (rc == 0) rc = fcopyfile(in, out, NULL, COPYFILE_METADATA);
    e = errno == EEXIST && out >= 0 ? EBUSY : errno;
    if (out >= 0) close(out);
    closedir(d);
    errno = e;
    return rc;
}

/* ---- the folder ---- */

static void add_entry(Text *t, const char *url_path, const char *name, const struct stat *st, int is_root) {
    int dir = S_ISDIR(st->st_mode);
    char modified[64], created[64];
    struct tm tm;
    gmtime_r(&st->st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    gmtime_r(&st->st_birthtimespec.tv_sec, &tm);
    strftime(created, sizeof created, "%Y-%m-%dT%H:%M:%SZ", &tm);
    adds(t, "<D:response><D:href>");
    add_url(t, url_path);
    if (dir && url_path[strlen(url_path) - 1] != '/') adds(t, "/");
    adds(t, "</D:href><D:propstat><D:prop><D:displayname>");
    add_xml(t, name);
    addf(t, "</D:displayname><D:getlastmodified>%s</D:getlastmodified><D:creationdate>%s</D:creationdate>", modified, created);
    if (dir) {
        adds(t, "<D:resourcetype><D:collection/></D:resourcetype>");
    } else {
        addf(t, "<D:resourcetype/><D:getcontentlength>%lld</D:getcontentlength><D:getcontenttype>application/octet-stream</D:getcontenttype>"
                "<D:getetag>\"%llx-%llx\"</D:getetag>",
             (long long)st->st_size, (unsigned long long)st->st_size, (unsigned long long)st->st_mtimespec.tv_sec);
    }
    adds(t, "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
            "<D:lockdiscovery/>");
    if (is_root) {
        struct statfs fs;
        if (statfs(root, &fs) == 0) {
            addf(t, "<D:quota-available-bytes>%llu</D:quota-available-bytes><D:quota-used-bytes>%llu</D:quota-used-bytes>",
                 (unsigned long long)fs.f_bavail * fs.f_bsize, (unsigned long long)(fs.f_blocks - fs.f_bfree) * fs.f_bsize);
        }
    }
    adds(t, "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>");
}

/* Sends what there is of a long listing, so that memory does not grow with the folder. */
static int listing_send(Conn *c, Request *r, Text *t, int *started) {
    char line[256];
    if (t->failed) return -1;
    if (!*started) {
        if (r->http10) r->close = 1; /* it has no chunks: the listing ends where the connection does */
        int n = snprintf(line, sizeof line, "HTTP/1.1 207 Multi-Status\r\nServer: Henge\r\nContent-Type: application/xml; charset=utf-8\r\n%s%s\r\n",
                         r->http10 ? "" : "Transfer-Encoding: chunked\r\n", r->close ? "Connection: close\r\n" : "");
        if (send_all(c, line, (size_t)n) != 0) return -1;
        *started = 1;
    }
    int n = snprintf(line, sizeof line, "%zx\r\n", t->len);
    if ((!r->http10 && send_all(c, line, (size_t)n) != 0) || send_all(c, t->s, t->len) != 0 || (!r->http10 && send_all(c, "\r\n", 2) != 0)) return -1;
    t->len = 0;
    return 0;
}

static int do_propfind(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Place p;
    struct stat st;
    if (find_place(r->path, 1, &p) != 0) return respond_empty(c, r, 404, "Not Found");
    if (place_stat(&p, &st) != 0 || S_ISLNK(st.st_mode)) {
        close(p.dir);
        return respond_empty(c, r, 404, "Not Found");
    }
    int fd = S_ISDIR(st.st_mode) && r->depth != 0 ? openat(p.dir, p.name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
    close(p.dir);
    Text t = {0};
    int started = 0, rc = 0;
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    const char *slash = strrchr(r->path, '/');
    int is_root = strcmp(r->path, "/") == 0;
    add_entry(&t, r->path, is_root ? "Henge" : (slash && slash[1] ? slash + 1 : r->path), &st, is_root);
    if (fd >= 0) {
        DIR *d = fdopendir(fd);
        struct dirent *e;
        while (rc == 0 && d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, TEMP_PREFIX, strlen(TEMP_PREFIX))) continue;
            char url[PATH_MAX];
            struct stat cs;
            if (snprintf(url, sizeof url, "%s%s%s", r->path, r->path[strlen(r->path) - 1] == '/' ? "" : "/", e->d_name) >= (int)sizeof url) continue;
            if (fstatat(fd, e->d_name, &cs, AT_SYMLINK_NOFOLLOW) != 0 || !(S_ISREG(cs.st_mode) || S_ISDIR(cs.st_mode))) continue; /* no links */
            add_entry(&t, url, e->d_name, &cs, 0);
            if (t.len >= LISTING_PIECE) rc = listing_send(c, r, &t, &started);
        }
        if (d) closedir(d);
        else close(fd);
    }
    adds(&t, "</D:multistatus>");
    if (t.failed) rc = -1;
    if (rc == 0 && started) {
        rc = listing_send(c, r, &t, &started);
        if (rc == 0 && !r->http10) rc = send_all(c, "0\r\n\r\n", 5);
    } else if (rc == 0) {
        rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    }
    free(t.s);
    return rc;
}

static int do_proppatch(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>");
    add_url(&t, r->path);
    adds(&t, "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>");
    int rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Place p;
    struct stat st;
    if (find_place(r->path, 1, &p) != 0) return respond_empty(c, r, 404, "Not Found");
    int fd = openat(p.dir, p.name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(p.dir);
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    long long from = 0, to = st.st_size - 1;
    int partial = 0;
    if (r->range_from >= 0 || r->range_to >= 0) {
        if (r->range_from < 0) { /* the last N bytes */
            from = st.st_size > r->range_to ? st.st_size - r->range_to : 0;
        } else {
            from = r->range_from;
            if (r->range_to >= 0 && r->range_to < to) to = r->range_to;
        }
        if (from >= st.st_size && st.st_size > 0) {
            close(fd);
            char h[80];
            snprintf(h, sizeof h, "Content-Range: bytes */%lld\r\n", (long long)st.st_size);
            return respond(c, r, 416, "Range Not Satisfiable", h, NULL, 0);
        }
        partial = 1;
    }
    long long len = st.st_size ? to - from + 1 : 0;
    char modified[64];
    struct tm tm;
    gmtime_r(&st.st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nServer: Henge\r\nContent-Length: %lld\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                     "Last-Modified: %s\r\nETag: \"%llx-%llx\"\r\n",
                     partial ? "206 Partial Content" : "200 OK", len, modified, (unsigned long long)st.st_size,
                     (unsigned long long)st.st_mtimespec.tv_sec);
    if (partial) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, (long long)st.st_size);
    n += snprintf(head + n, sizeof head - (size_t)n, "%s\r\n", r->close ? "Connection: close\r\n" : "");
    int rc = send_all(c, head, (size_t)n);
    if (rc == 0 && strcmp(r->method, "HEAD") != 0) {
        static const size_t piece = 256 * 1024;
        char *buf = malloc(piece);
        if (!buf) rc = -1;
        long long at = from, left = len;
        while (rc == 0 && left > 0) {
            ssize_t got = pread(fd, buf, (size_t)left < piece ? (size_t)left : piece, at);
            if (got <= 0) rc = -1;
            else {
                rc = send_all(c, buf, (size_t)got);
                at += got, left -= got;
            }
        }
        free(buf);
    }
    close(fd);
    return rc;
}

/* Into a temporary file beside it, then renamed, so a transfer cut short leaves the old file alone. */
static int do_put(Conn *c, Request *r) {
    Place p;
    char temp[64];
    struct stat st;
    if (find_place(r->path, 0, &p) != 0) {
        int gone = errno == ENOENT;
        if (body_discard(c, r) != 0) return -1;
        return gone ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 403, "Forbidden");
    }
    int existed = place_stat(&p, &st) == 0;
    /* A link is replaced, unless it is to a folder: only that much is asked about where it leads. */
    if (existed && (S_ISDIR(st.st_mode) || (S_ISLNK(st.st_mode) && fstatat(p.dir, p.name, &st, 0) == 0 && S_ISDIR(st.st_mode)))) {
        close(p.dir);
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    static const size_t piece = 256 * 1024;
    char *buf = malloc(piece);
    temp_name(temp);
    int fd = buf ? openat(p.dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600) : -1;
    if (fd < 0) {
        free(buf);
        close(p.dir);
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 507, "Insufficient Storage");
    }
    fchmod(fd, 0644);
    body_ready(c, r);
    int full = 0;
    for (;;) {
        ssize_t got = body_read(c, r, buf, piece);
        if (got < 0) { /* the client went away: no response to give */
            close(fd);
            unlinkat(p.dir, temp, 0);
            close(p.dir);
            free(buf);
            return -1;
        }
        if (got == 0) break;
        if (!full) {
            for (ssize_t done = 0; done < got;) {
                ssize_t w = write(fd, buf + done, (size_t)(got - done));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    full = 1;
                    break;
                }
                done += w;
            }
        }
    }
    free(buf);
    close(fd);
    if (!full && renameat(p.dir, temp, p.dir, p.name) != 0) full = 1;
    if (full) unlinkat(p.dir, temp, 0);
    close(p.dir);
    if (full) {
        return respond_empty(c, r, 507, "Insufficient Storage");
    }
    return existed ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 201, "Created");
}

static int do_delete(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Place p;
    if (strcmp(r->path, "/") == 0) return respond_empty(c, r, 403, "Forbidden");
    int rc = find_place(r->path, 0, &p), e = errno;
    if (rc == 0) {
        rc = remove_entry(p.dir, p.name), e = errno;
        close(p.dir);
    }
    if (rc != 0) return e == ENOENT ? respond_empty(c, r, 404, "Not Found") : respond_empty(c, r, 403, "Forbidden");
    return respond_empty(c, r, 204, "No Content");
}

static int do_mkcol(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Place p;
    int rc, e;
    if (strcmp(r->path, "/") == 0) {
        rc = mkdir(root, 0755), e = errno; /* back, if the person deleted it */
    } else if ((rc = find_place(r->path, 0, &p)) != 0) {
        e = errno;
    } else {
        rc = mkdirat(p.dir, p.name, 0755), e = errno;
        close(p.dir);
    }
    if (rc == 0) return respond_empty(c, r, 201, "Created");
    if (e == EEXIST) return respond_empty(c, r, 405, "Method Not Allowed");
    if (e == ENOENT) return respond_empty(c, r, 409, "Conflict");
    return respond_empty(c, r, 403, "Forbidden");
}

/* Returns the response's status. What was at `to` is put aside first and removed only once the new one is there. */
static int move_copy(const Place *from, const Place *to, int move, int overwrite) {
    struct stat a, b;
    if (place_stat(from, &a) != 0) return 404;
    int existed = place_stat(to, &b) == 0;
    if (existed && !overwrite) return 412;
    if (S_ISDIR(a.st_mode) && is_below(to->dir, &a)) return 403;
    if (existed && S_ISDIR(b.st_mode) && is_below(from->dir, &b)) return 403;
    int done = existed ? 204 : 201;
    /* One name for two spellings of it ("Foo" and "foo"), and a file over a file: a rename does it by itself. Two
       hard links to one file need the long way, because renaming one to the other does nothing. */
    int simple = !existed || (same_file(&a, &b) ? S_ISDIR(a.st_mode) || a.st_nlink == 1 : !S_ISDIR(a.st_mode) && !S_ISDIR(b.st_mode));
    if (move && simple) return renameat(from->dir, from->name, to->dir, to->name) == 0 ? done : errno == ENOENT ? 409 : 403;
    char aside[64];
    temp_name(aside);
    if (existed) {
        if (renameat(to->dir, to->name, to->dir, aside) != 0) return 403;
        if (place_stat(from, &a) != 0) { /* the source went with it: they were one name */
            put_back(to->dir, aside, to->name);
            return move ? done : 403;
        }
    }
    int rc = move ? renameat(from->dir, from->name, to->dir, to->name) : copy_entry(from->dir, from->name, to->dir, to->name, 0), e = errno;
    if (rc != 0) {
        if (!move && e != EEXIST) remove_entry(to->dir, to->name);
        if (existed) put_back(to->dir, aside, to->name);
        return e == ENOENT ? 409 : 403;
    }
    if (existed) remove_entry(to->dir, aside);
    return done;
}

static int do_move_copy(Conn *c, Request *r, int move) {
    if (body_discard(c, r) != 0) return -1;
    if (!r->destination[0] || strcmp(r->path, "/") == 0 || strcmp(r->destination, "/") == 0) return respond_empty(c, r, 400, "Bad Request");
    static pthread_mutex_t copy_mu = PTHREAD_MUTEX_INITIALIZER; /* one COPY at a time, for the descriptors it holds */
    Place from, to;
    if (find_place(r->path, !move, &from) != 0) return respond_empty(c, r, 404, "Not Found");
    int status;
    if (find_place(r->destination, 0, &to) != 0) {
        status = errno == ENOENT ? 409 : 403;
    } else {
        if (!move) pthread_mutex_lock(&copy_mu);
        status = move_copy(&from, &to, move, r->overwrite);
        if (!move) pthread_mutex_unlock(&copy_mu);
        close(to.dir);
    }
    close(from.dir);
    return respond_empty(c, r, status, status == 201 ? "Created" : status == 204 ? "No Content" : status == 404 ? "Not Found" :
                         status == 409 ? "Conflict" : status == 412 ? "Precondition Failed" : "Forbidden");
}

static int do_lock(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    static unsigned long counter;
    char token[128];
    const char *open_ = strchr(r->if_header, '<'), *end = open_ ? strchr(open_, '>') : NULL;
    if (open_ && end && (size_t)(end - open_) < sizeof token) { /* a refresh keeps its token */
        snprintf(token, sizeof token, "%.*s", (int)(end - open_ - 1), open_ + 1);
    } else {
        snprintf(token, sizeof token, "opaquelocktoken:henge-%lx-%lx", (unsigned long)time(NULL), __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED));
    }
    int status = 200;
    Place p;
    struct stat st;
    if (find_place(r->path, 0, &p) != 0) return errno == ENOENT ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 403, "Forbidden");
    if (place_stat(&p, &st) != 0) { /* locking a name that isn't there makes an empty file */
        int fd = openat(p.dir, p.name, O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644);
        if (fd < 0) {
            close(p.dir);
            return respond_empty(c, r, 409, "Conflict");
        }
        close(fd);
        status = 201;
    }
    close(p.dir);
    Text t = {0};
    addf(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
             "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>"
             "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>%s</D:href></D:locktoken></D:activelock></D:lockdiscovery></D:prop>",
         token);
    char headers[256];
    snprintf(headers, sizeof headers, "Content-Type: application/xml; charset=utf-8\r\nLock-Token: <%s>\r\n", token);
    int rc = respond(c, r, status, status == 201 ? "Created" : "OK", headers, t.s, t.len);
    free(t.s);
    return rc;
}

/* ---- /.henge/ ---- */

/* What "curl -s http://10.0.2.4/.henge/install | sh" runs in macOS. */
static const char install_script[] =
    "#!/bin/sh\n"
    "D=\"$HOME/Library/Application Support/Henge\"\n"
    "P=\"$HOME/Library/LaunchAgents/com.henge.agent.plist\"\n"
    "mkdir -p \"$D\" \"$HOME/Library/LaunchAgents\"\n"
    "launchctl bootout \"gui/$(id -u)/com.henge.agent\" 2>/dev/null\n"
    "curl -fsS http://" HV_SHARE_ADDR "/.henge/agent | gunzip > \"$D/henge-agent\" || { echo 'Could not reach Henge.'; exit 1; }\n"
    "chmod 755 \"$D/henge-agent\"\n"
    "cat > \"$P\" <<EOF\n"
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>com.henge.agent</string>\n"
    "<key>ProgramArguments</key><array><string>$D/henge-agent</string></array>\n"
    "<key>RunAtLoad</key><true/><key>KeepAlive</key><true/>\n"
    "<key>LimitLoadToSessionType</key><string>Aqua</string>\n"
    "<key>ProcessType</key><string>Background</string>\n"
    "</dict></plist>\n"
    "EOF\n"
    "launchctl bootstrap \"gui/$(id -u)\" \"$P\"\n"
    "echo 'Henge is set up. You can close this window.'\n";

/* What "curl -s http://10.0.2.4/.henge/lighten | sh" runs in macOS: less background work and drawing, for a Mac
   whose CPUs are emulated: less animation and drawing, and the system part (update checks, Time Machine) with the
   Mac's password once. Apple's own background agents can't be turned off with System Integrity Protection on
   (launchctl disable of gui/ agents did not survive a log out on the Mac bench, 2026-11-08), so it doesn't try.
   Reduce Motion and Reduce Transparency need System Settings (a script can't write com.apple.universalaccess).
   Nothing reads the script's own stdin (sh is reading the script from it). */
static const char lighten_script[] =
    "#!/bin/sh\n"
    "echo 'Making macOS lighter for Henge...'\n"
    "defaults write com.apple.universalaccess reduceMotion -bool true 2>/dev/null </dev/null || "
    "echo '  Reduce Motion: turn it on in System Settings, Accessibility, Motion.'\n"
    "defaults write com.apple.universalaccess reduceTransparency -bool true 2>/dev/null </dev/null || "
    "echo '  Reduce Transparency: turn it on in System Settings, Accessibility, Display.'\n"
    "defaults write -g NSAutomaticWindowAnimationsEnabled -bool false </dev/null\n"
    "defaults write -g NSWindowResizeTime -float 0.001 </dev/null\n"
    "defaults write com.apple.dock launchanim -bool false </dev/null\n"
    "defaults -currentHost write com.apple.screensaver idleTime -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 1 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 1 </dev/null\n"
    "W=\"/System/Library/Desktop Pictures/Solid Colors/Black.png\"\n"
    "[ -f \"$W\" ] || W=$(ls \"/System/Library/Desktop Pictures/Solid Colors/\"*.png 2>/dev/null | head -1)\n"
    "if [ -n \"$W\" ]; then\n"
    "  osascript -l JavaScript - \"$W\" >/dev/null 2>&1 <<'JS'\n"
    "ObjC.import('AppKit');\n"
    "function run(argv) {\n"
    "  var url = $.NSURL.fileURLWithPath(argv[0]), screens = $.NSScreen.screens;\n"
    "  for (var i = 0; i < screens.count; i++)\n"
    "    $.NSWorkspace.sharedWorkspace.setDesktopImageURLForScreenOptionsError(url, screens.objectAtIndex(i), $({}), null);\n"
    "}\n"
    "JS\n"
    "fi\n"
    "killall Dock 2>/dev/null\n"
    "echo 'Done: window and Dock animations, desktop widgets, the screen saver and a moving wallpaper are off.'\n"
    "echo 'Also turn on Reduce Motion and Reduce Transparency: System Settings, Accessibility.'\n"
    "echo 'Log out and back in for all of it to take effect. To undo: curl -s http://" HV_SHARE_ADDR "/.henge/unlighten | sh'\n";

/* And back. The wallpaper stays as it is: pick one in System Settings. */
static const char unlighten_script[] =
    "#!/bin/sh\n"
    "defaults write com.apple.universalaccess reduceMotion -bool false 2>/dev/null </dev/null\n"
    "defaults write com.apple.universalaccess reduceTransparency -bool false 2>/dev/null </dev/null\n"
    "defaults delete -g NSAutomaticWindowAnimationsEnabled 2>/dev/null </dev/null\n"
    "defaults delete -g NSWindowResizeTime 2>/dev/null </dev/null\n"
    "defaults delete com.apple.dock launchanim 2>/dev/null </dev/null\n"
    "defaults -currentHost delete com.apple.screensaver idleTime 2>/dev/null </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 0 </dev/null\n"
    "killall Dock 2>/dev/null\n"
    "echo 'Back as it was, apart from the wallpaper (System Settings, Wallpaper).'\n"
    "echo 'Log out and back in (or restart) for all of it to take effect.'\n";

static int serve_agent(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    int fd = agent_path[0] ? open(agent_path, O_RDONLY) : -1;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    char *data = malloc((size_t)st.st_size);
    ssize_t got = data ? pread(fd, data, (size_t)st.st_size, 0) : -1;
    close(fd);
    int rc = got == st.st_size ? respond(c, r, 200, "OK", "Content-Type: application/octet-stream\r\n", data, (size_t)got)
                               : respond_empty(c, r, 500, "Internal Server Error");
    free(data);
    return rc;
}

/* GET ?since=N waits up to 25 s for a newer clipboard than N. */
static int clipboard_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = 0;
    const char *q = strstr(r->query, "since=");
    if (q) since = strtoul(q + 6, NULL, 10);
    struct timespec until;
    struct timeval now;
    gettimeofday(&now, NULL);
    until.tv_sec = now.tv_sec + 25;
    until.tv_nsec = now.tv_usec * 1000;
    pthread_mutex_lock(&clip_mu);
    agent_seen = time(NULL);
    while (device_seq <= since && pthread_cond_timedwait(&clip_cond, &clip_mu, &until) != ETIMEDOUT) {}
    agent_seen = time(NULL);
    unsigned long seq = device_seq;
    char *text = seq > since && device_clip ? strdup(device_clip) : NULL;
    pthread_mutex_unlock(&clip_mu);
    char headers[64];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\n", seq);
    int rc = text ? respond(c, r, 200, "OK", headers, text, strlen(text)) : respond(c, r, 204, "No Content", headers, NULL, 0);
    free(text);
    return rc;
}

static int clipboard_put(Conn *c, Request *r) {
    size_t len = 0;
    clip_enter(c);
    char *text = body_small(c, r, &len);
    clip_leave();
    if (!text) return -1;
    pthread_mutex_lock(&clip_mu);
    free(guest_clip);
    guest_clip = text;
    agent_seen = time(NULL);
    pthread_mutex_unlock(&clip_mu);
    return respond_empty(c, r, 204, "No Content");
}

static int serve_henge(Conn *c, Request *r) {
    const char *what = r->path + strlen("/.henge/");
    if (!strcmp(what, "install") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", install_script, sizeof install_script - 1);
    }
    if ((!strcmp(what, "lighten") || !strcmp(what, "unlighten")) && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        const char *s = what[0] == 'l' ? lighten_script : unlighten_script;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", s, strlen(s));
    }
    if (!strcmp(what, "agent") && !strcmp(r->method, "GET")) return serve_agent(c, r);
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "GET")) return clipboard_get(c, r);
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "PUT")) return clipboard_put(c, r);
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 404, "Not Found");
}

/* ---- requests ---- */

static int header_is(const char *line, const char *name, const char **value) {
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) != 0 || line[n] != ':') return 0;
    const char *v = line + n + 1;
    while (*v == ' ' || *v == '\t') v++;
    *value = v;
    return 1;
}

/* 1 with a request, 0 when the client is done, -1 on a malformed one. */
static int read_request(Conn *c, Request *r) {
    static __thread char head[HEAD_MAX];
    size_t n = 0;
    for (;;) {
        char ch;
        ssize_t got = conn_read(c, &ch, 1);
        if (got <= 0) return n ? -1 : 0;
        if (n + 1 >= sizeof head) return -1;
        head[n++] = ch;
        if (n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4)) break;
        if (n == 2 && !memcmp(head, "\r\n", 2)) n = 0; /* blank lines between requests */
    }
    head[n] = 0;
    memset(r, 0, sizeof *r);
    r->range_from = r->range_to = -1;
    r->overwrite = 1;
    r->depth = 1;
    char *line = head, *eol = strstr(line, "\r\n");
    if (!eol) return -1; /* a zero byte before the first line's end */
    *eol = 0;
    char version[16];
    if (sscanf(line, "%15s %32767s %15s", r->method, r->target, version) != 3) return -1;
    char *query = strchr(r->target, '?');
    if (query) {
        *query++ = 0;
        snprintf(r->query, sizeof r->query, "%s", query);
    }
    /* A client may send the whole URL. */
    if (!strncasecmp(r->target, "http://", 7)) {
        char *p = strchr(r->target + 7, '/');
        memmove(r->target, p ? p : "/", strlen(p ? p : "/") + 1);
    }
    if (decode_path(r->target, r->path, sizeof r->path) != 0) return -1;
    if (!strcmp(version, "HTTP/1.0")) r->close = r->http10 = 1;
    for (line = eol + 2; *line; line = eol + 2) {
        eol = strstr(line, "\r\n");
        if (!eol) break;
        *eol = 0;
        const char *v;
        if (header_is(line, "Content-Length", &v)) r->length = strtoll(v, NULL, 10);
        else if (header_is(line, "Transfer-Encoding", &v)) r->chunked = strcasestr(v, "chunked") != NULL;
        else if (header_is(line, "Expect", &v)) r->expect_continue = strcasestr(v, "100-continue") != NULL;
        else if (header_is(line, "Connection", &v)) r->close = strcasestr(v, "close") != NULL || r->close;
        else if (header_is(line, "Depth", &v)) r->depth = v[0] == '0' ? 0 : 1;
        else if (header_is(line, "Overwrite", &v)) r->overwrite = v[0] != 'F' && v[0] != 'f';
        else if (header_is(line, "If", &v)) snprintf(r->if_header, sizeof r->if_header, "%s", v);
        else if (header_is(line, "Destination", &v)) {
            const char *p = v;
            if (!strncasecmp(p, "http://", 7) || !strncasecmp(p, "https://", 8)) {
                p = strchr(strstr(p, "//") + 2, '/');
                if (!p) p = "/";
            }
            if (decode_path(p, r->destination, sizeof r->destination) != 0) r->destination[0] = 0;
        } else if (header_is(line, "Range", &v) && !strncasecmp(v, "bytes=", 6)) {
            long long a = -1, b = -1;
            const char *s = v + 6;
            if (*s == '-') b = strtoll(s + 1, NULL, 10);
            else {
                char *end;
                a = strtoll(s, &end, 10);
                if (*end == '-' && end[1]) b = strtoll(end + 1, NULL, 10);
            }
            r->range_from = a, r->range_to = b;
        }
    }
    return 1;
}

static int handle(Conn *c, Request *r) {
    if (!strncmp(r->path, "/.henge/", 8)) return serve_henge(c, r);
    const char *m = r->method;
    if (!strcmp(m, "OPTIONS")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK",
                       "DAV: 1, 2\r\nMS-Author-Via: DAV\r\nAllow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, PROPFIND, PROPPATCH, MOVE, COPY, LOCK, UNLOCK\r\n", NULL, 0);
    }
    if (!strcmp(m, "PROPFIND")) return do_propfind(c, r);
    if (!strcmp(m, "PROPPATCH")) return do_proppatch(c, r);
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return do_get(c, r);
    if (!strcmp(m, "PUT")) return do_put(c, r);
    if (!strcmp(m, "DELETE")) return do_delete(c, r);
    if (!strcmp(m, "MKCOL")) return do_mkcol(c, r);
    if (!strcmp(m, "MOVE")) return do_move_copy(c, r, 1);
    if (!strcmp(m, "COPY")) return do_move_copy(c, r, 0);
    if (!strcmp(m, "LOCK")) return do_lock(c, r);
    if (!strcmp(m, "UNLOCK")) {
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 204, "No Content");
    }
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 405, "Method Not Allowed");
}

static void *connection(void *arg) {
    Conn *c = arg;
    Request *r = malloc(sizeof *r);
    while (r) {
        int got = read_request(c, r);
        if (got <= 0) {
            if (got < 0) {
                memset(r, 0, sizeof *r);
                strcpy(r->method, "GET");
                r->close = 1;
                respond_empty(c, r, 400, "Bad Request");
            }
            break;
        }
        if (getenv("HV_SHARE_LOG")) fprintf(stderr, "share: %s %s\n", r->method, r->path);
        if (handle(c, r) != 0 || r->close) break;
    }
    conn_leave(c);
    free(r);
    free(c);
    return NULL;
}

static void *listener(void *arg) {
    int server = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            usleep(100000);
            continue;
        }
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
        Conn *c = calloc(1, sizeof *c);
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        if (conn_enter(c) != 0) {
            static const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nServer: Henge\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send(fd, busy, sizeof busy - 1, MSG_DONTWAIT);
            close(fd);
            free(c);
            continue;
        }
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, connection, c) != 0) {
            conn_leave(c);
            free(c);
        }
        pthread_attr_destroy(&a);
    }
    return NULL;
}

int hv_share_start(const char *folder, const char *socket_path, const char *agent) {
    static int started;
    if (started) return 0;
    if (!realpath(folder, root)) return -1;
    if (agent) snprintf(agent_path, sizeof agent_path, "%s", agent);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(socket_path) >= sizeof addr.sun_path) {
        fprintf(stderr, "hengevm: share: socket path too long: %s\n", socket_path);
        return -1;
    }
    strcpy(addr.sun_path, socket_path);
    unlink(socket_path);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0 || bind(server, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(server, 16) != 0) {
        fprintf(stderr, "hengevm: share: %s: %s\n", socket_path, strerror(errno));
        if (server >= 0) close(server);
        return -1;
    }
    chmod(socket_path, 0600);
    pthread_t t;
    pthread_create(&t, NULL, listener, (void *)(intptr_t)server);
    pthread_detach(t);
    started = 1;
    return 0;
}

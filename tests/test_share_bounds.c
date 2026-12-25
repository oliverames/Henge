/* The shared folder's server (host/share.c) over its Unix socket: what a request may reach, what a move or a copy
   leaves behind, and what connections may hold. And what vm.c reads from boot_args (host/boot_args.h). */
#include "boot_args.h"
#include "share.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc/malloc.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static char base[] = "/tmp/henge-share-XXXXXX", sock[64];
static char reply[4 << 20]; /* the last response, NUL-terminated */
static size_t reply_len;

/* A path below the test's own folder; a few may be in use at once. */
static const char *at(const char *fmt, ...) {
    static char paths[4][512];
    static int turn;
    char *p = paths[turn++ % 4];
    int n = snprintf(p, 512, "%s/", base);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p + n, 512 - (size_t)n, fmt, ap);
    va_end(ap);
    return p;
}
static void put_file(const char *path, const char *text) {
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
        perror(path);
        exit(1);
    }
    close(fd);
}
static int holds(const char *path, const char *text) {
    char got[64] = "";
    int fd = open(path, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, got, sizeof got - 1);
    if (fd >= 0) close(fd);
    return n == (ssize_t)strlen(text) && memcmp(got, text, (size_t)n) == 0;
}
static int is_there(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}
static int is_link(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

/* ---- requests ---- */

static int dial(void) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    strcpy(addr.sun_path, sock);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct timeval patience = {.tv_sec = 30};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof patience);
    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        perror("connect");
        exit(1);
    }
    return fd;
}
static int send_bytes(int fd, const void *p, size_t n) {
    for (const char *s = p; n;) {
        ssize_t w = send(fd, s, n, 0);
        if (w <= 0) return -1;
        s += w, n -= (size_t)w;
    }
    return 0;
}
/* Everything until the server closes; returns the status, or 0 without one. */
static int read_reply(int fd) {
    reply_len = 0;
    ssize_t n;
    while (reply_len + 1 < sizeof reply && (n = read(fd, reply + reply_len, sizeof reply - 1 - reply_len)) > 0) reply_len += (size_t)n;
    reply[reply_len] = 0;
    int status = 0;
    return sscanf(reply, "HTTP/1.1 %d", &status) == 1 ? status : 0;
}
static int ask_raw(const void *bytes, size_t n) {
    int fd = dial();
    send_bytes(fd, bytes, n);
    int status = read_reply(fd);
    close(fd);
    return status;
}
static int ask(const char *method, const char *path, const char *headers, const char *body) {
    char request[2048];
    int n = snprintf(request, sizeof request, "%s %s HTTP/1.1\r\nHost: 10.0.2.4\r\nConnection: close\r\n%sContent-Length: %zu\r\n\r\n%s", method, path,
                     headers, strlen(body), body);
    return ask_raw(request, (size_t)n);
}
static int ask_to(const char *method, const char *from, const char *to) {
    char headers[512];
    snprintf(headers, sizeof headers, "Destination: http://10.0.2.4%s\r\n", to);
    return ask(method, from, headers, "");
}
static const char *body(void) {
    const char *end = strstr(reply, "\r\n\r\n");
    return end ? end + 4 : "";
}

/* ---- the folder ---- */

static void test_links(void) {
    mkdir(at("in/real"), 0755);
    put_file(at("in/real/a"), "inside");
    mkdir(at("in/tree"), 0755);
    put_file(at("in/tree/f"), "plain");
    symlink(at("out"), at("in/outdir"));
    symlink(at("out/secret"), at("in/outfile"));
    symlink(at("out/made"), at("in/dangling"));
    symlink(at("out/secret"), at("in/tree/l"));
    symlink("../real/a", at("in/tree/k"));
    symlink("real", at("in/inner"));

    /* A link out of the folder leads nowhere. */
    CHECK(ask("GET", "/outdir/secret", "", "") == 404);
    CHECK(ask("GET", "/outfile", "", "") == 404);
    CHECK(ask("PROPFIND", "/outdir/", "Depth: 1\r\n", "") == 404);
    CHECK(ask("PROPFIND", "/outfile", "Depth: 0\r\n", "") == 404);
    CHECK(ask("PUT", "/outdir/new", "", "x") == 403);
    CHECK(ask("PUT", "/outdir/secret", "", "x") == 403);
    CHECK(ask("DELETE", "/outdir/secret", "", "") == 403);
    CHECK(ask("MKCOL", "/outdir/d", "", "") == 403);
    CHECK(ask("LOCK", "/outdir/made", "", "") == 403);
    ask("LOCK", "/dangling", "", "");
    CHECK(ask_to("MOVE", "/outdir/secret", "/x") == 404);
    CHECK(ask_to("MOVE", "/real/a", "/outdir/a") == 403);
    CHECK(ask_to("COPY", "/real/a", "/outdir/a") == 403);
    CHECK(ask_to("COPY", "/outdir", "/x") == 404);
    CHECK(ask_to("COPY", "/outdir/secret", "/x") == 404);
    CHECK(!is_there(at("in/x")));
    CHECK(holds(at("in/real/a"), "inside"));

    /* Nor does one in a folder that is copied; one to a file inside is copied as the file. */
    CHECK(ask_to("COPY", "/tree", "/tree2") == 201);
    CHECK(holds(at("in/tree2/f"), "plain"));
    CHECK(is_link(at("in/tree2/l")));
    CHECK(ask("GET", "/tree2/l", "", "") == 404);
    CHECK(!is_link(at("in/tree2/k")) && holds(at("in/tree2/k"), "inside"));

    /* A link to a file inside reads as the file. */
    CHECK(ask("PROPFIND", "/tree/k", "Depth: 0\r\n", "") == 207);
    CHECK(ask("GET", "/tree/k", "", "") == 200 && strcmp(body(), "inside") == 0);

    /* A link to a folder inside works. */
    CHECK(ask("GET", "/inner/a", "", "") == 200 && strcmp(body(), "inside") == 0);
    CHECK(ask("PROPFIND", "/inner/", "Depth: 1\r\n", "") == 207 && strstr(reply, "<D:href>/inner/a</D:href>"));
    CHECK(ask("PUT", "/inner/b", "", "new") == 201 && holds(at("in/real/b"), "new"));
    CHECK(ask("PUT", "/inner/b", "", "newer") == 204 && holds(at("in/real/b"), "newer"));
    CHECK(ask("DELETE", "/inner/b", "", "") == 204 && !is_there(at("in/real/b")));

    /* Deleting a link deletes the link. */
    CHECK(ask("DELETE", "/outdir", "", "") == 204 && !is_there(at("in/outdir")));
    CHECK(ask("DELETE", "/tree2", "", "") == 204 && !is_there(at("in/tree2")));
    CHECK(holds(at("out/secret"), "outside"));
    int entries = 0;
    DIR *d = opendir(at("out"));
    while (d && readdir(d)) entries++;
    if (d) closedir(d);
    CHECK(entries == 3); /* . .. secret */
}

static void test_move_copy(void) {
    /* The folder itself stays, however it is spelled. */
    put_file(at("in/keep"), "kept");
    CHECK(ask("DELETE", "/", "", "") == 403);
    CHECK(ask("DELETE", "//", "", "") == 403);
    CHECK(ask("DELETE", "/./", "", "") == 403);
    CHECK(ask_to("COPY", "/keep", "/") == 400);
    CHECK(ask_to("MOVE", "/keep", "//") == 400);
    CHECK(holds(at("in/keep"), "kept"));

    /* One file under two spellings. */
    CHECK(ask_to("MOVE", "/keep", "//keep") == 204);
    CHECK(holds(at("in/keep"), "kept"));
    CHECK(ask_to("MOVE", "/keep", "/./keep") == 204);
    CHECK(holds(at("in/keep"), "kept"));
    CHECK(ask_to("COPY", "/keep", "//keep") == 403);
    CHECK(holds(at("in/keep"), "kept"));

    mkdir(at("in/Foo"), 0755);
    put_file(at("in/Foo/f"), "folder");
    put_file(at("in/Bar"), "file");
    if (is_there(at("in/foo"))) {
        CHECK(ask_to("MOVE", "/Foo", "/foo") == 204);
        CHECK(holds(at("in/foo/f"), "folder"));
        CHECK(ask_to("MOVE", "/Bar", "/bar") == 204);
        CHECK(holds(at("in/bar"), "file"));
    } else {
        printf("skipped: a rename that only changes case (this volume tells case apart)\n");
    }

    /* Two hard links are two names: moving one onto the other leaves one. */
    put_file(at("in/h1"), "linked");
    CHECK(link(at("in/h1"), at("in/h2")) == 0);
    CHECK(ask_to("MOVE", "/h1", "/h2") == 204);
    CHECK(!is_there(at("in/h1")) && holds(at("in/h2"), "linked"));

    /* Into itself, or over the folder it is in. */
    mkdir(at("in/d"), 0755);
    put_file(at("in/d/x"), "deep");
    CHECK(ask_to("MOVE", "/d/x", "/d") == 403);
    CHECK(ask_to("COPY", "/d/x", "/d") == 403);
    CHECK(ask_to("MOVE", "/d", "/d/y") == 403);
    CHECK(ask_to("COPY", "/d", "/d/y") == 403);
    CHECK(holds(at("in/d/x"), "deep") && !is_there(at("in/d/y")));

    /* The ordinary cases. */
    CHECK(ask_to("COPY", "/d", "/e") == 201 && holds(at("in/e/x"), "deep"));
    put_file(at("in/e/z"), "extra");
    CHECK(ask_to("COPY", "/d", "/e") == 204 && holds(at("in/e/x"), "deep") && !is_there(at("in/e/z")));
    CHECK(ask_to("COPY", "/keep", "/e") == 204 && holds(at("in/e"), "kept"));
    CHECK(ask_to("MOVE", "/e", "/h2") == 204 && holds(at("in/h2"), "kept") && !is_there(at("in/e")));
    CHECK(ask_to("MOVE", "/d", "/h2") == 204 && holds(at("in/h2/x"), "deep") && !is_there(at("in/d")));
    CHECK(ask("MOVE", "/h2", "Overwrite: F\r\nDestination: /keep\r\n", "") == 412 && holds(at("in/keep"), "kept"));
    CHECK(ask_to("MOVE", "/h2", "/none/x") == 409 && holds(at("in/h2/x"), "deep"));
    CHECK(ask_to("MOVE", "/none", "/keep") == 404 && holds(at("in/keep"), "kept"));
    CHECK(ask("PUT", "/none/x", "", "x") == 409);
    CHECK(ask("PUT", "/h2", "", "x") == 405);
    CHECK(ask("MKCOL", "/h2/n", "", "") == 201 && ask("MKCOL", "/h2/n", "", "") == 405);
    CHECK(ask("LOCK", "/h2/l", "", "") == 201 && holds(at("in/h2/l"), ""));
    CHECK(ask("DELETE", "/h2", "", "") == 204 && !is_there(at("in/h2")));

    /* Nothing put aside stays behind. */
    DIR *d = opendir(at("in"));
    for (struct dirent *e; d && (e = readdir(d));) CHECK(strncmp(e->d_name, ".henge-put-", 11) != 0);
    if (d) closedir(d);
}

enum { COPY_LEVELS = 32 }; /* COPY_DEPTH in share.c */

/* A folder of `levels` folders, each in the one before; returns the path of the last. */
static const char *put_levels(const char *name, int levels) {
    static char path[512];
    snprintf(path, sizeof path, "%s", at("in/%s", name));
    mkdir(path, 0755);
    for (int i = 1; i < levels; i++) {
        strcat(path, "/d");
        mkdir(path, 0755);
    }
    return path;
}

/* How many names in a folder start with `start`; `found` gets the last one's path. */
static int names(const char *folder, const char *start, char found[512]) {
    int n = 0;
    DIR *d = opendir(folder);
    for (struct dirent *e; d && (e = readdir(d));)
        if (strncmp(e->d_name, start, strlen(start)) == 0) {
            if (found) snprintf(found, 512, "%s/%s", folder, e->d_name);
            n++;
        }
    if (d) closedir(d);
    return n;
}

/* A copy that fails leaves what it was to replace. */
static void test_failed_copy(void) {
    char found[512] = "";
    put_levels("levels", COPY_LEVELS);
    CHECK(ask_to("COPY", "/levels", "/levels2") == 201);
    put_levels("deeper", COPY_LEVELS + 1);
    put_file(at("in/old"), "original");
    CHECK(ask_to("COPY", "/deeper", "/old") == 403);
    CHECK(holds(at("in/old"), "original"));
    CHECK(names(at("in"), ".henge-put-", NULL) == 0);

    /* When the part that was copied can't be removed (its files are locked), the old one stays beside it, in sight.
       Locked files at every level, named so that some are listed before the next level in any order. */
    char path[512];
    snprintf(path, sizeof path, "%s", at("in/deeper"));
    for (int i = 0; i < COPY_LEVELS; i++) {
        char file[600];
        for (int k = 0; k < 4; k++) {
            snprintf(file, sizeof file, "%s/%c%d-%d", path, k % 2 ? 'z' : 'a', i, k);
            put_file(file, "x");
            CHECK(chflags(file, UF_IMMUTABLE) == 0);
        }
        strcat(path, "/d");
    }
    CHECK(ask_to("COPY", "/deeper", "/old") == 403);
    CHECK(names(at("in"), ".henge-put-", NULL) == 0);
    CHECK(names(at("in"), "old.old-", found) == 1 && holds(found, "original"));
}

static int run(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int run(const char *fmt, ...) {
    char command[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(command, sizeof command, fmt, ap);
    va_end(ap);
    return system(command);
}

/* The same on an exFAT volume, which can't rename without replacing (RENAME_EXCL). */
static void test_failed_copy_exfat(void) {
    static const char limited[] = "/usr/bin/perl -e 'alarm 60; exec @ARGV' /usr/bin/hdiutil"; /* hdiutil can hang */
    mkdir(at("in/vol"), 0755);
    if (run("%s create -quiet -size 16m -fs ExFAT -volname HENGETEST '%s/x.dmg' </dev/null", limited, base) != 0 ||
        run("%s attach -quiet -nobrowse -mountpoint '%s/in/vol' '%s/x.dmg' </dev/null", limited, base, base) != 0) {
        printf("skipped: a failed copy on exFAT (no disk image could be made and attached)\n");
        return;
    }
    int fd = open(at("in/vol/old"), O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (fd < 0 || write(fd, "original", 8) != 8) {
        printf("skipped: a failed copy on exFAT (the volume can't be written: %s)\n", strerror(errno));
    } else {
        put_levels("deeper-too", COPY_LEVELS + 1);
        CHECK(ask_to("COPY", "/deeper-too", "/vol/old") == 403);
        CHECK(holds(at("in/vol/old"), "original"));
        CHECK(names(at("in/vol"), ".henge-put-", NULL) == 0);
    }
    if (fd >= 0) close(fd);
    if (run("%s detach -quiet -force '%s/in/vol' </dev/null", limited, base) != 0) fprintf(stderr, "could not detach %s/in/vol\n", base);
}

/* Several copies asked for at once hold no more descriptors than one. */
static void test_copies_at_once(void) {
    enum { COPIES = 6, FILES = 300 };
    const char *last = put_levels("source", COPY_LEVELS);
    for (int i = 0; i < FILES; i++) {
        char file[600];
        snprintf(file, sizeof file, "%s/file-%03d", last, i);
        put_file(file, "x");
    }
    struct rlimit was, low;
    CHECK(getrlimit(RLIMIT_NOFILE, &was) == 0);
    low = was;
    low.rlim_cur = 170; /* one copy takes 64, and each request asked for here about 5; six copies would take 384 */
    CHECK(setrlimit(RLIMIT_NOFILE, &low) == 0);
    int fds[COPIES];
    for (int i = 0; i < COPIES; i++) {
        char request[256];
        fds[i] = dial();
        int n = snprintf(request, sizeof request, "COPY /source HTTP/1.1\r\nDestination: /copy%d\r\nConnection: close\r\n\r\n", i);
        CHECK(send_bytes(fds[i], request, (size_t)n) == 0);
    }
    for (int i = 0; i < COPIES; i++) {
        CHECK(read_reply(fds[i]) == 201);
        close(fds[i]);
    }
    CHECK(setrlimit(RLIMIT_NOFILE, &was) == 0);
}

static int count(const char *s, const char *what) {
    int n = 0;
    while ((s = strstr(s, what))) n++, s += strlen(what);
    return n;
}

static void test_listing(void) {
    enum { FILES = 1000 };
    mkdir(at("in/many"), 0755);
    for (int i = 0; i < FILES; i++) put_file(at("in/many/file-%04d", i), "");
    CHECK(ask("PROPFIND", "/many/", "Depth: 1\r\n", "") == 207);
    CHECK(strstr(reply, "Transfer-Encoding: chunked\r\n") != NULL && strstr(reply, "Content-Length") == NULL);
    /* Join the chunks where they are. */
    char *from = strstr(reply, "\r\n\r\n"), *to;
    int whole = 0;
    if (from) {
        char *start = to = from += 4;
        for (;;) {
            char *data;
            unsigned long n = strtoul(from, &data, 16);
            if (data == from || strncmp(data, "\r\n", 2) != 0 || n > (size_t)(reply + reply_len - data)) break;
            if (n == 0) {
                whole = 1;
                break;
            }
            memmove(to, data + 2, n);
            to += n, from = data + 2 + n + 2;
        }
        *to = 0;
        CHECK(whole);
        CHECK(count(start, "<D:response>") == FILES + 1 && count(start, "</D:response>") == FILES + 1);
        CHECK(to - start > 16 && strcmp(to - 16, "</D:multistatus>") == 0);
    }
    static const char old[] = "PROPFIND /many/ HTTP/1.0\r\nDepth: 1\r\n\r\n";
    CHECK(ask_raw(old, sizeof old - 1) == 207);
    CHECK(strstr(reply, "chunked") == NULL && count(reply, "<D:response>") == FILES + 1);
}

/* ---- connections ---- */

/* What is allocated now. The process's footprint also has freed memory that the system keeps for a while. */
static uint64_t allocated(void) {
    malloc_statistics_t info;
    malloc_zone_statistics(NULL, &info);
    return info.size_in_use;
}

static void test_clipboard_memory(void) {
    enum { SENDERS = 40, MB = 1 << 20 };
    static char piece[MB];
    memset(piece, 'x', sizeof piece);
    static const char head[] = "PUT /.henge/clipboard HTTP/1.1\r\nContent-Length: 16777216\r\n\r\n";
    uint64_t before = allocated();
    int fds[SENDERS];
    for (int i = 0; i < SENDERS; i++) { /* 15 MB of 16, and then nothing */
        fds[i] = dial();
        CHECK(send_bytes(fds[i], head, sizeof head - 1) == 0);
        for (int k = 0; k < 15; k++) send_bytes(fds[i], piece, sizeof piece);
    }
    uint64_t after = allocated();
    printf("%d clipboards at once: %llu -> %llu bytes allocated\n", SENDERS, (unsigned long long)before, (unsigned long long)after);
    CHECK(after <= before + 100 * (uint64_t)MB); /* one is 16 MB; all of them would be 600 MB */
    CHECK(ask("PUT", "/.henge/clipboard", "", "hello") == 204);
    char *text = hv_share_take_clipboard();
    CHECK(text && strcmp(text, "hello") == 0);
    free(text);
    for (int i = 0; i < SENDERS; i++) close(fds[i]);
}

static const char options[] = "OPTIONS / HTTP/1.1\r\n\r\n";

/* A connection that has been answered once and now waits. */
static int dial_idle(void) {
    for (int tries = 0; tries < 500; tries++) {
        int fd = dial();
        char got[1024];
        size_t n = 0;
        ssize_t r = 0;
        send_bytes(fd, options, sizeof options - 1);
        while (n + 1 < sizeof got && (r = read(fd, got + n, sizeof got - 1 - n)) > 0) {
            n += (size_t)r;
            got[n] = 0;
            if (strstr(got, "\r\n\r\n")) break;
        }
        if (r > 0 && !strncmp(got, "HTTP/1.1 200", 12)) return fd;
        close(fd);
        usleep(10000); /* the server is still closing earlier connections */
    }
    return -1;
}

static void test_connections(void) {
    enum { PLACES = 32 }; /* CONNS_MAX in share.c */
    int fds[PLACES];
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (int i = 0; i < PLACES; i++) {
        fds[i] = dial_idle();
        CHECK(fds[i] >= 0);
    }
    int fd = dial();
    uint64_t took = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start; /* without the wait for an answer that does not come */
    int status = read_reply(fd);
    close(fd);
    if (took < HV_SHARE_QUIET_SECONDS * 1000000000ull) CHECK(status == 503);
    else printf("skipped: a full server refuses (this Mac was too slow to fill it)\n");
    /* When they have been quiet for long, a new one gets in. */
    sleep(HV_SHARE_QUIET_SECONDS + 1);
    CHECK(ask("OPTIONS", "/", "", "") == 200);
    for (int i = 0; i < PLACES; i++)
        if (fds[i] >= 0) close(fds[i]);
}

static void test_zero_byte(void) {
    CHECK(ask_raw("\0\r\n\r\n", 5) == 400);
    CHECK(ask("OPTIONS", "/", "", "") == 200);
}

/* ---- boot_args ---- */

enum { RAM = 64 << 20 };

static int screen(uint64_t base_at, uint64_t row, uint64_t w, uint64_t h, HvBootScreen *s) {
    uint64_t q[16] = {0};
    q[5] = base_at, q[7] = row, q[8] = w, q[9] = h, q[10] = 32;
    return hv_boot_screen((const uint8_t *)q, RAM, s);
}

static void test_boot_screen(void) {
    HvBootScreen s;
    CHECK(screen(VMAPPLE_MEM + 0x100000, 5120, 1280, 1024, &s) == 0);
    CHECK(s.offset == 0x100000 && s.width == 1280 && s.height == 1024 && s.stride == 5120);
    CHECK(screen(VMAPPLE_MEM + 0x100000, 1366 * 4 + 40, 1366, 768, &s) == 0 && s.stride == 5504); /* padded rows */
    CHECK(screen(VMAPPLE_MEM + RAM - 5120 * 1024, 5120, 1280, 1024, &s) == 0);
    CHECK(screen(VMAPPLE_MEM + RAM - 5120 * 1024 + 4, 5120, 1280, 1024, &s) != 0);
    CHECK(screen(VMAPPLE_MEM - 4, 5120, 1280, 1024, &s) != 0);
    CHECK(screen(VMAPPLE_MEM, 5116, 1280, 1024, &s) != 0);
    /* Sums and products that come out small in 64 bits. */
    CHECK(screen(0xfffffc0070000000ull, 0x100001400ull, 1280, 1024, &s) != 0);
    CHECK(screen(VMAPPLE_MEM + (1ull << 42) - 0x800000, (1ull << 54) - (1ull << 32) + 0x2000, 320, 1024, &s) != 0);
    CHECK(screen(VMAPPLE_MEM, 0x400200100080041ull, 1920, 8191, &s) != 0);
    /* A row that is no screen's, though it fits. */
    CHECK(screen(VMAPPLE_MEM, RAM / 200, 1280, 200, &s) != 0);
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

enum { TREE = 100, CORNER = 96 }; /* its size, and where the value of `corner` is: its last four bytes */

/* A root with one child, "product", which has a u32 `corner`. */
static void put_tree(uint8_t *p) {
    memset(p, 0, TREE);
    put32(p + 4, 1);
    put32(p + 8, 2);
    memcpy(p + 16, "name", 4);
    put32(p + 48, 8);
    memcpy(p + 52, "product", 8);
    memcpy(p + 60, "corner", 6);
    put32(p + 92, 4);
    put32(p + CORNER, 7);
}

static void test_device_tree(void) {
    enum { SIZE = 0x10000 };
    uint8_t *ram = mmap(NULL, SIZE + 0x4000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (ram == MAP_FAILED || mprotect(ram + SIZE, 0x4000, PROT_NONE) != 0) {
        perror("mmap");
        exit(1);
    }
    uint64_t q[14] = {0};
    q[0] = 0x00010002; /* revision 2, version 1 */
    q[1] = 0xfffffe0000000000ull, q[2] = VMAPPLE_MEM, q[3] = SIZE;
    HvBootTree tree;

    /* At the very end of RAM, with a page after it that can't be touched. */
    q[12] = q[1] + SIZE - TREE;
    memcpy(ram, q, sizeof q);
    put32(ram + 0x68, TREE);
    put_tree(ram + SIZE - TREE);
    CHECK(hv_boot_tree(ram, SIZE, &tree) == 0);
    CHECK(tree.offset == SIZE - TREE && tree.len == TREE && tree.room == TREE);
    put32(ram + 0x68, 0xffffffff); /* the guest changes it after the check */
    uint32_t len = tree.len;
    hv_adt_patch(ram + tree.offset, &len, tree.room, "absent/corner=1,product/corner=9,+product/more=5,+absent/more=5");
    CHECK(len == TREE);
    CHECK(get32(ram + tree.offset + CORNER) == 9);
    CHECK(hv_boot_tree(ram, SIZE, &tree) != 0);
    put32(ram + 0x68, TREE + 4);
    CHECK(hv_boot_tree(ram, SIZE, &tree) != 0);

    /* With room after it, a property is added and the tree grows. */
    q[12] = q[1] + 0x4000;
    memcpy(ram, q, sizeof q);
    put32(ram + 0x68, TREE);
    put_tree(ram + 0x4000);
    CHECK(hv_boot_tree(ram, SIZE, &tree) == 0 && tree.room == 0x4000);
    len = tree.len;
    hv_adt_patch(ram + tree.offset, &len, tree.room, "+product/more=5,product/corner=8");
    CHECK(len == TREE + 40);
    CHECK(get32(ram + 0x4000 + 8) == 3 && strcmp((char *)ram + 0x4000 + 16, "more") == 0 && get32(ram + 0x4000 + 52) == 5);
    CHECK(get32(ram + 0x4000 + 40 + CORNER) == 8);
    munmap(ram, SIZE + 0x4000);

    /* Nodes each in the one before, the last without a child: nothing is wrong with them but how deep they go. */
    enum { DEEP = 1000000, LEVELS = HV_ADT_DEPTH + 1 };
    uint8_t *deep = calloc(DEEP, 8);
    uint64_t next = 0;
    for (int i = 0; i < LEVELS - 1; i++) put32(deep + i * 8 + 4, 1);
    CHECK(adt_skip(deep, DEEP * 8ull, 0, &next, 0) == 0 && next == LEVELS * 8);
    put32(deep + (LEVELS - 1) * 8 + 4, 1);
    CHECK(adt_skip(deep, DEEP * 8ull, 0, &next, 0) != 0);
    for (int i = LEVELS; i < DEEP - 1; i++) put32(deep + i * 8 + 4, 1);
    CHECK(adt_skip(deep, DEEP * 8ull, 0, &next, 0) != 0);
    len = DEEP * 8;
    hv_adt_patch(deep, &len, len, "+product/more=5");
    CHECK(len == DEEP * 8);
    free(deep);
}

static void clean_up(void) {
    char command[256];
    snprintf(command, sizeof command, "/usr/bin/chflags -R nouchg '%s'; /bin/rm -rf '%s'", base, base);
    if (system(command) != 0) fprintf(stderr, "could not remove %s\n", base);
}

int main(void) {
    alarm(420); /* hdiutil may take 60 seconds three times */
    signal(SIGPIPE, SIG_IGN);
    test_boot_screen();
    test_device_tree();
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(sock, sizeof sock, "%s/s", base);
    mkdir(at("in"), 0755);
    mkdir(at("out"), 0755);
    put_file(at("out/secret"), "outside");
    if (hv_share_start(at("in"), sock, NULL) != 0) {
        fprintf(stderr, "the server did not start\n");
        return 1;
    }
    test_links();
    test_move_copy();
    test_failed_copy();
    test_failed_copy_exfat();
    test_copies_at_once();
    test_listing();
    test_zero_byte();
    test_clipboard_memory();
    test_connections();
    clean_up();
    printf("shared folder and boot_args: %d failures\n", failures);
    return failures != 0;
}

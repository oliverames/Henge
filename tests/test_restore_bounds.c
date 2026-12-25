/* The restore libraries (third_party, as tools/build_ios_restore.sh builds them) against a device that sends
   what a restore never does: names, lengths and addresses out of range, and connections that end early. Everything
   stays in this process, on loopback sockets and in a folder of its own; there is no guest. */
#include "libimobiledevice/src/idevice.h"
#include "libimobiledevice/src/property_list_service.h"
#include "idevicerestore/src/idevicerestore.h"
#include "idevicerestore/src/asr.h"
#include "idevicerestore/src/ipsw.h"
#include "idevicerestore/src/restore.h"
#include "usbmuxd/src/device.h"

#include <curl/curl.h>
#include <libimobiledevice/reverse_proxy.h>
#include <libimobiledevice-glue/socket.h>
#include <plist/plist.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <malloc/malloc.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
/* For what the rest of a test needs. */
#define NEED(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

/* usbmuxd's conf.h asks for a config.h of its own. */
int config_set_config_dir(const char *path);
int config_has_device_record(const char *udid);
int config_get_device_record(const char *udid, char **record_data, uint64_t *record_size);
int config_set_device_record(const char *udid, char *record_data, uint64_t record_size);
int config_remove_device_record(const char *udid);

/* The archive's calls to free come here. Between hold_begin and hold_end, this thread's freed blocks are filled and
   kept instead, so that a write to one shows. */
static _Thread_local int holding;
static struct { unsigned char *p; size_t n; } held[256];
static int nheld;

void free(void *p) {
    if (!p) return;
    if (holding && nheld < 256) {
        held[nheld].p = p;
        held[nheld].n = malloc_size(p);
        memset(p, 0xa5, held[nheld].n);
        nheld++;
        return;
    }
    malloc_zone_free(malloc_zone_from_ptr(p), p);
}
static void hold_begin(void) { holding = 1; }
/* Returns how many of the blocks were written to. */
static int hold_end(void) {
    int written = 0;
    holding = 0;
    for (int i = 0; i < nheld; i++) {
        int dirty = 0;
        for (size_t k = 0; k < held[i].n; k++) dirty |= held[i].p[k] != 0xa5;
        written += dirty;
        free(held[i].p);
    }
    nheld = 0;
    return written;
}

/* ---- the USB side: what usbmuxd sends is looked at, not sent ---- */

#define TCP_AT 16 /* after the version 2 mux header */
static uint8_t last_packet[16384];
static int last_len, packets;

int usb_init(void) { return 0; }
void usb_shutdown(void) {}
const char *usb_get_serial(struct usb_device *dev) { (void)dev; return "TEST"; }
uint32_t usb_get_location(struct usb_device *dev) { (void)dev; return 1; }
uint16_t usb_get_pid(struct usb_device *dev) { (void)dev; return PID_APPLE_T2_COPROCESSOR; } /* no preflight */
uint64_t usb_get_speed(struct usb_device *dev) { (void)dev; return 480000000; }
void usb_get_fds(struct fdlist *list) { (void)list; }
int usb_get_timeout(void) { return 1000; }
int usb_send(struct usb_device *dev, const unsigned char *buf, int length) {
    (void)dev;
    memcpy(last_packet, buf, (size_t)length);
    last_len = length;
    packets++;
    free((void *)buf);
    return 0;
}
int usb_discover(void) { return 0; }
void usb_autodiscover(int enable) { (void)enable; }
int usb_process(void) { return 0; }
int usb_process_timeout(int msec) { (void)msec; return 0; }

/* host/libusb_shim.c is in the archive; nothing here gets as far as its device. */
#include "usb_host.h"
int hv_usb_reset(HvVirtioUsb *d, int timeout_ms) { (void)d; (void)timeout_ms; return HV_USB_EGONE; }
int hv_usb_control(HvVirtioUsb *d, uint8_t type, uint8_t req, uint16_t value, uint16_t index, void *data, uint16_t len,
                   int timeout_ms) {
    (void)d; (void)type; (void)req; (void)value; (void)index; (void)data; (void)len; (void)timeout_ms;
    return HV_USB_EGONE;
}
int hv_vusb_online(HvVirtioUsb *d, uint32_t *session) { (void)d; *session = 0; return 0; }
int hv_vusb_send(HvVirtioUsb *d, uint8_t type, uint8_t ep, const void *data, uint32_t len) {
    (void)d; (void)type; (void)ep; (void)data; (void)len;
    return -1;
}
int hv_vusb_send_in(HvVirtioUsb *d, uint8_t ep, uint32_t len) { (void)d; (void)ep; (void)len; return -1; }
int hv_vusb_recv(HvVirtioUsb *d, uint8_t ep, HvVusbMsg *m, int timeout_ms) {
    (void)d; (void)ep; (void)m; (void)timeout_ms;
    return -1;
}

/* ---- sockets ---- */

static int listen_loopback(uint16_t *port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    NEED(fd >= 0);
    NEED(bind(fd, (struct sockaddr *)&a, sizeof a) == 0);
    NEED(listen(fd, 16) == 0);
    NEED(getsockname(fd, (struct sockaddr *)&a, &n) == 0);
    *port = ntohs(a.sin_port);
    return fd;
}
static int readable(int fd, int timeout_ms) {
    struct pollfd p = {.fd = fd, .events = POLLIN};
    return poll(&p, 1, timeout_ms) == 1;
}
static int accept_one(int lfd) {
    NEED(readable(lfd, 10000));
    int fd = accept(lfd, NULL, NULL);
    NEED(fd >= 0);
    return fd;
}
static int connect_loopback(uint16_t port) {
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    NEED(fd >= 0);
    NEED(connect(fd, (struct sockaddr *)&a, sizeof a) == 0);
    return fd;
}
static void put(int fd, const void *p, size_t n) { NEED(send(fd, p, n, 0) == (ssize_t)n); }
/* Read exactly n bytes; 0 if the other side closed or nothing came for 10 seconds. */
static int get(int fd, void *p, size_t n) {
    for (size_t done = 0; done < n;) {
        if (!readable(fd, 10000)) return 0;
        ssize_t r = recv(fd, (char *)p + done, n - done, 0);
        if (r <= 0) return 0;
        done += (size_t)r;
    }
    return 1;
}
/* Whether the other side closes within the time, whatever it sends before. */
static int closes(int fd, int timeout_ms) {
    char b[256];
    while (readable(fd, timeout_ms))
        if (recv(fd, b, sizeof b, 0) <= 0) return 1;
    return 0;
}

/* ---- addresses ---- */

/* The archive's calls to getifaddrs come here: interfaces that are the same on every machine. */
static struct { struct ifaddrs ifa; struct sockaddr_storage addr, mask; } ifs[4];
static int no_interfaces;

static void interface(int i, int family, const char *addr, const char *mask, unsigned flags) {
    size_t at = family == AF_INET ? offsetof(struct sockaddr_in, sin_addr) : offsetof(struct sockaddr_in6, sin6_addr);
    size_t n = family == AF_INET ? 4 : 16;
    ifs[i].addr.ss_family = ifs[i].mask.ss_family = (sa_family_t)family;
    ifs[i].addr.ss_len = (uint8_t)(family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6));
    NEED(inet_pton(family, addr, (uint8_t *)&ifs[i].addr + at) == 1);
    ifs[i].ifa = (struct ifaddrs){.ifa_name = "test", .ifa_flags = flags, .ifa_addr = (struct sockaddr *)&ifs[i].addr};
    if (!mask) return;
    uint8_t *m = (uint8_t *)&ifs[i].mask + at;
    NEED(inet_pton(family, mask, m) == 1);
    while (n && !m[n - 1]) n--;
    memset(m + n, 0xff, 8); /* a mask ends with its last byte that is not zero; what follows is not part of it */
    ifs[i].mask.ss_len = (uint8_t)(at + n);
    ifs[i].ifa.ifa_netmask = (struct sockaddr *)&ifs[i].mask;
}
int getifaddrs(struct ifaddrs **out) {
    static struct ifaddrs bare = {.ifa_name = "test"}; /* one without an address */
    if (no_interfaces) { errno = ENOMEM; return -1; }
    interface(0, AF_INET6, "2620:0:1234:5::10", "ffff:ffff:ffff:ffff::", IFF_UP | IFF_BROADCAST);
    interface(1, AF_INET, "17.1.2.3", "255.255.255.0", IFF_UP | IFF_BROADCAST);
    interface(2, AF_INET6, "2a02:1:2:3::4", "ffff:ffff:ffff:ffff::", IFF_UP | IFF_POINTOPOINT);
    interface(3, AF_INET, "17.9.9.9", NULL, IFF_UP | IFF_BROADCAST);
    bare.ifa_next = &ifs[0].ifa;
    for (int i = 0; i < 3; i++) ifs[i].ifa.ifa_next = &ifs[i + 1].ifa;
    *out = &bare;
    return 0;
}
void freeifaddrs(struct ifaddrs *list) { (void)list; }

static int is_public(const char *text) {
    struct sockaddr_in a4 = {.sin_family = AF_INET};
    struct sockaddr_in6 a6 = {.sin6_family = AF_INET6};
    if (inet_pton(AF_INET, text, &a4.sin_addr) == 1) return socket_addr_is_public((struct sockaddr *)&a4);
    NEED(inet_pton(AF_INET6, text, &a6.sin6_addr) == 1);
    return socket_addr_is_public((struct sockaddr *)&a6);
}

static void test_addresses(void) {
    static const char *const local[] = {
        "0.0.0.0", "10.0.2.2", "10.255.255.255", "100.64.0.1", "100.127.255.255", "127.0.0.1", "127.255.255.254",
        "169.254.169.254", "172.16.0.1", "172.31.255.255", "192.168.0.1", "192.168.255.255", "224.0.0.1",
        "239.255.255.250", "240.0.0.1", "255.255.255.255",
        "::", "::1", "fe80::1", "febf::1", "fec0::1", "fc00::1", "fd12:3456::1", "ff02::1",
        "::ffff:127.0.0.1", "::ffff:192.168.1.1", "::127.0.0.1", "64:ff9b::10.0.0.1", "2002:7f00:1::1",
        /* this device's own, and those on its networks */
        "2620:0:1234:5::10", "2620:0:1234:5:ffff:ffff:ffff:ffff", "2a02:1:2:3::4", "17.1.2.3", "17.1.2.200", "17.9.9.9",
        "::ffff:17.1.2.200", "64:ff9b::17.1.2.3",
    };
    static const char *const outside[] = {
        "17.253.144.10", "1.1.1.1", "9.255.255.255", "11.0.0.0", "100.63.255.255", "100.128.0.0", "126.255.255.255",
        "128.0.0.1", "169.253.255.255", "169.255.0.0", "172.15.255.255", "172.32.0.0", "192.167.255.255", "192.169.0.0",
        "198.18.0.1", "223.255.255.255",
        "2620:0:1234:4::10", "2620:0:1234:6::10", "2a02:1:2:3::5", "17.1.1.255", "17.1.3.0", "17.9.9.8",
        "2620:149:af0::10", "2a01:b740::1", "::ffff:17.253.144.10", "64:ff9b::17.253.144.10", "2002:11fd:900a::1",
    };
    for (size_t i = 0; i < sizeof local / sizeof *local; i++)
        if (is_public(local[i])) { fprintf(stderr, "FAIL: %s counts as public\n", local[i]); failures++; }
    for (size_t i = 0; i < sizeof outside / sizeof *outside; i++)
        if (!is_public(outside[i])) { fprintf(stderr, "FAIL: %s does not count as public\n", outside[i]); failures++; }
    no_interfaces = 1;
    CHECK(!is_public("1.1.1.1"));
    no_interfaces = 0;

    uint16_t port;
    int lfd = listen_loopback(&port);
    CHECK(socket_connect_public("127.0.0.1", port) < 0);
    CHECK(socket_connect_public("localhost", port) < 0);
    CHECK(!readable(lfd, 100));
    int fd = socket_connect("127.0.0.1", port); /* the host's own connections go on */
    CHECK(fd >= 0);
    if (fd >= 0) socket_close(fd);
    close(lfd);
}

/* ---- the curl stand-in ---- */

static size_t swallow(char *p, size_t size, size_t n, void *arg) { (void)p; (void)arg; return size * n; }

static CURLcode fetch(const char *url, long public_only) {
    CURL *c = curl_easy_init();
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, swallow);
    curl_easy_setopt(c, CURLOPT_HENGE_PUBLIC_ONLY, public_only);
    CURLcode r = curl_easy_perform(c);
    curl_easy_cleanup(c);
    return r;
}

static void test_fetch(void) {
    uint16_t port;
    int lfd = listen_loopback(&port);
    char url[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%u/", port);
    CHECK(fetch(url, 1) != CURLE_OK);
    snprintf(url, sizeof url, "http://localhost:%u/", port);
    CHECK(fetch(url, 1) != CURLE_OK);
    snprintf(url, sizeof url, "http://[::ffff:127.0.0.1]:%u/", port);
    CHECK(fetch(url, 1) != CURLE_OK);
    CHECK(!readable(lfd, 100));
    CHECK(fetch("file:///etc/hosts", 1) != CURLE_OK);
    CHECK(fetch("file:///etc/hosts", 0) != CURLE_OK);
    CHECK(fetch("data:text/plain,hello", 1) != CURLE_OK);
    close(lfd);
    /* No address, and a header that is not UTF-8: refused or left out, where they ended the process */
    CURL *c = curl_easy_init();
    CHECK(curl_easy_perform(c) == CURLE_URL_MALFORMAT);
    struct curl_slist *headers = curl_slist_append(NULL, "X-Name: \xff\xfe");
    curl_easy_setopt(c, CURLOPT_URL, url); /* nothing listens there now */
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    CHECK(curl_easy_perform(c) == CURLE_COULDNT_CONNECT);
    curl_slist_free_all(headers);
    curl_easy_cleanup(c);
}

/* ---- usbmuxd ---- */

static void test_pair_records(const char *base) {
    char dir[512], outside[512];
    snprintf(dir, sizeof dir, "%s/lockdown", base);
    snprintf(outside, sizeof outside, "%s/outside.plist", base);
    NEED(config_set_config_dir(dir) == 0);
    static char text[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict><key>HostID</key>"
                         "<string>A</string></dict></plist>";
    FILE *f = fopen(outside, "w");
    NEED(f != NULL);
    fputs(text, f);
    fclose(f);

    static const char *const bad[] = {"../outside", "a/../../outside", "/etc/x", ".", "", "a.b"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        char *data = NULL;
        uint64_t size = 0;
        CHECK(config_get_device_record(bad[i], &data, &size) == -EINVAL);
        CHECK(data == NULL);
        free(data);
        CHECK(config_set_device_record(bad[i], text, sizeof text - 1) == -EINVAL);
        CHECK(config_remove_device_record(bad[i]) == -EINVAL);
        CHECK(!config_has_device_record(bad[i]));
    }
    CHECK(access(outside, F_OK) == 0);

    /* The two forms of an identifier that devices have. */
    static const char *const good[] = {"00008103-001A2B3C4D5E6F70", "0123456789abcdef0123456789abcdef01234567"};
    for (size_t i = 0; i < sizeof good / sizeof *good; i++) {
        char *data = NULL;
        uint64_t size = 0;
        CHECK(config_set_device_record(good[i], text, sizeof text - 1) == 0);
        CHECK(config_has_device_record(good[i]));
        CHECK(config_get_device_record(good[i], &data, &size) == 0 && data && size > 0);
        free(data);
        CHECK(config_remove_device_record(good[i]) == 0);
    }
    unlink(outside);
    rmdir(dir);
}

/* A client's message, given to usbmuxd in the two steps in which its loop reads one. */
static void client_message(int peer, int cfd, const void *msg, uint32_t len) {
    put(peer, msg, len);
    NEED(readable(cfd, 10000));
    client_process(cfd, POLLIN);
    if (len > sizeof(struct usbmuxd_header)) client_process(cfd, POLLIN);
}

static void test_client_state(void) {
    uint16_t port;
    int lfd = listen_loopback(&port), peer = connect_loopback(port), cfd = client_accept(lfd);
    NEED(cfd >= 0);
    struct usbmuxd_header h = {.length = sizeof h, .message = MESSAGE_LISTEN, .tag = 1};
    client_message(peer, cfd, &h, sizeof h);
    CHECK(!closes(peer, 100));
    /* A second command closes a client that listens, and it is not touched after that. */
    hold_begin();
    client_message(peer, cfd, &h, sizeof h);
    CHECK(nheld > 0);
    CHECK(hold_end() == 0);
    CHECK(closes(peer, 10000));
    close(peer);
    close(lfd);
}

static struct usb_device *const usb = (struct usb_device *)&last_len; /* only its address is used */
static uint8_t *page_end; /* memory that ends here: the next page faults */

/* Hand usbmuxd a packet that ends where the memory does. */
static void device_packet(uint32_t version, uint32_t protocol, const void *body, uint32_t len, const void *more, uint32_t more_len) {
    uint32_t header = version < 2 ? 8 : 16, total = header + len + more_len;
    uint32_t h[4] = {htonl(protocol), htonl(total), htonl(0xfeedface), 0};
    uint8_t *p = page_end - total;
    memcpy(p, h, header);
    if (len) memcpy(p + header, body, len);
    if (more_len) memcpy(p + header + len, more, more_len);
    device_data_input(usb, p, total);
}

static void test_device_packets(void) {
    enum { VERSION = 0, CONTROL = 1, TCP = 6, ROOM = 32768 };
    size_t page = (size_t)getpagesize();
    uint8_t *m = mmap(NULL, ROOM + page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    NEED(m != MAP_FAILED);
    page_end = m + ROOM;
    NEED(mprotect(page_end, page, PROT_NONE) == 0);

    NEED(device_add(usb) == 0);
    device_packet(0, CONTROL, "\x07ok", 3, NULL, 0); /* before the version is known the header is 8 bytes */
    device_data_input(usb, memset(page_end - 4, 0, 4), 4);
    uint32_t v[3] = {htonl(2), 0, 0};
    device_packet(0, VERSION, v, sizeof v, NULL, 0);
    /* Now it is 16: a packet that is all of 8 bytes does not hold one. */
    device_packet(0, CONTROL, NULL, 0, NULL, 0);
    device_packet(2, CONTROL, NULL, 0, NULL, 0);
    device_packet(2, CONTROL, "\x03" "end", 4, NULL, 0);

    struct device_info *list = NULL;
    NEED(device_get_list(1, &list) == 1);
    int id = list[0].id;
    free(list);
    uint16_t port;
    int lfd = listen_loopback(&port), peer = connect_loopback(port), cfd = client_accept(lfd);
    NEED(cfd >= 0);
    struct usbmuxd_connect_request r = {.header = {.length = sizeof r, .message = MESSAGE_CONNECT, .tag = 2},
                                        .device_id = (uint32_t)id, .port = htons(1234)};
    client_message(peer, cfd, &r, sizeof r);
    struct tcphdr th;
    NEED(last_len >= TCP_AT + (int)sizeof th);
    memcpy(&th, last_packet + TCP_AT, sizeof th);
    NEED(th.th_flags == TH_SYN);

    struct tcphdr in = {.th_sport = th.th_dport, .th_dport = th.th_sport, .th_off = 5, .th_flags = TH_SYN | TH_ACK,
                        .th_win = htons(512)};
    device_packet(2, TCP, &in, sizeof in, NULL, 0);
    /* The client reads nothing. What fits its 256 KB buffer is taken; the packet after that ends the connection,
       with a reset and nothing else sent. */
    static uint8_t data[16384 - TCP_AT - sizeof in];
    in.th_flags = TH_ACK;
    for (size_t sent = 0; sent + sizeof data <= 262144; sent += sizeof data)
        device_packet(2, TCP, &in, sizeof in, data, sizeof data);
    memcpy(&th, last_packet + TCP_AT, sizeof th);
    CHECK(th.th_flags == TH_ACK);
    int before = packets;
    device_packet(2, TCP, &in, sizeof in, data, sizeof data);
    memcpy(&th, last_packet + TCP_AT, sizeof th);
    CHECK(packets == before + 1);
    CHECK(th.th_flags == TH_RST);
    CHECK(closes(peer, 10000));

    device_remove(usb);
    close(peer);
    close(lfd);
    munmap(m, ROOM + page);
}

/* ---- libplist ---- */

/* A binary plist of objects given as bytes, the first one the root. */
typedef struct { uint8_t *p; size_t n; uint32_t at[64]; int count; } Bplist;

static void object(Bplist *b, const void *p, size_t n) {
    b->at[b->count++] = (uint32_t)b->n;
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
static plist_err_t parse(Bplist *b, plist_t *out) {
    size_t table = b->n;
    for (int i = 0; i < b->count; i++) {
        uint32_t at = htonl(b->at[i]);
        memcpy(b->p + b->n, &at, 4);
        b->n += 4;
    }
    uint8_t *t = b->p + b->n;
    memset(t, 0, 32);
    t[6] = 4; /* bytes in an offset */
    t[7] = 1; /* and in a reference */
    t[15] = (uint8_t)b->count;
    for (int i = 0; i < 8; i++) t[31 - i] = (uint8_t)(table >> (8 * i));
    b->n += 32;
    *out = NULL;
    return plist_from_bin((const char *)b->p, (uint32_t)b->n, out);
}
static Bplist bplist(size_t room) {
    Bplist b = {.p = malloc(room), .n = 8};
    NEED(b.p != NULL);
    memcpy(b.p, "bplist00", 8);
    return b;
}
/* Arrays that each hold the next one twice, down to a number. */
static plist_err_t doubling(int levels, plist_t *out) {
    Bplist b = bplist(4096);
    for (int i = 0; i < levels; i++) object(&b, (uint8_t[]){0xa2, (uint8_t)(i + 1), (uint8_t)(i + 1)}, 3);
    object(&b, "\x10\x07", 2);
    plist_err_t r = parse(&b, out);
    free(b.p);
    return r;
}
/* An array that holds the same megabyte of data so many times. */
static plist_err_t repeated(int times, plist_t *out) {
    enum { MB = 1 << 20 };
    Bplist b = bplist(MB + 4096);
    uint8_t *o = malloc(MB + 6);
    NEED(o != NULL);
    memset(o, 1, MB + 6);
    memcpy(o, (uint8_t[]){0xaf, 0x11, (uint8_t)(times >> 8), (uint8_t)times}, 4);
    object(&b, o, 4 + (size_t)times);
    memset(o, 1, 6);
    memcpy(o, "\x4f\x12\x00\x10\x00\x00", 6);
    object(&b, o, MB + 6);
    free(o);
    plist_err_t r = parse(&b, out);
    free(b.p);
    return r;
}

static void test_plist(void) {
    plist_t p;
    /* Sharing as such is how the format saves space. */
    CHECK(doubling(10, &p) == PLIST_ERR_SUCCESS);
    CHECK(p && plist_array_get_size(p) == 2);
    plist_free(p);
    CHECK(repeated(3, &p) == PLIST_ERR_SUCCESS);
    CHECK(p && plist_array_get_size(p) == 3);
    plist_free(p);
    /* Two million nodes from 80 bytes, 400 MB from one. */
    CHECK(doubling(20, &p) != PLIST_ERR_SUCCESS);
    CHECK(p == NULL);
    plist_free(p);
    CHECK(repeated(400, &p) != PLIST_ERR_SUCCESS);
    CHECK(p == NULL);
    plist_free(p);
}

/* ---- libimobiledevice: a device on a loopback port ---- */

static struct sockaddr_in device_addr = {.sin_family = AF_INET};
static struct idevice_private device = {.udid = "TEST", .conn_type = CONNECTION_NETWORK, .conn_data = &device_addr};

static void test_plist_service(void) {
    static const uint32_t lengths[] = {0x7fffffff, 0xffffffff, (64u << 20) + 1};
    device_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (size_t i = 0; i < sizeof lengths / sizeof *lengths; i++) {
        struct lockdownd_service_descriptor svc = {0};
        int lfd = listen_loopback(&svc.port);
        property_list_service_client_t c = NULL;
        NEED(property_list_service_client_new(&device, &svc, &c) == PROPERTY_LIST_SERVICE_E_SUCCESS);
        int fd = accept_one(lfd);
        uint32_t len = htonl(lengths[i]);
        put(fd, &len, 4);
        close(fd);
        plist_t p = NULL;
        CHECK(property_list_service_receive_plist_with_timeout(c, &p, 10000) == PROPERTY_LIST_SERVICE_E_PLIST_ERROR);
        CHECK(p == NULL);
        property_list_service_client_free(c);
        close(lfd);
    }
}

static int proxy_terminating, proxy_freed, proxy_late;
static void proxy_log(reverse_proxy_client_t c, const char *msg, void *arg) {
    (void)c; (void)arg;
    if (!strcmp(msg, "Terminating")) __atomic_store_n(&proxy_terminating, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&proxy_freed, __ATOMIC_SEQ_CST)) __atomic_store_n(&proxy_late, 1, __ATOMIC_SEQ_CST);
}

/* Start the proxy's client; returns the device's end of its control connection. */
static int proxy_start(reverse_proxy_client_t *c, int *lfd) {
    uint16_t port;
    *lfd = listen_loopback(&port);
    device_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    NEED(reverse_proxy_client_create_with_port(&device, c, port) == REVERSE_PROXY_E_SUCCESS);
    reverse_proxy_client_set_log_callback(*c, proxy_log, NULL);
    int ctrl = accept_one(*lfd);
    uint8_t hello[11] = "HelloCtrl";
    hello[9] = (uint8_t)port; /* its connections come to the same port */
    hello[10] = (uint8_t)(port >> 8);
    put(ctrl, hello, sizeof hello);
    NEED(reverse_proxy_client_start_proxy(*c, 1) == REVERSE_PROXY_E_SUCCESS);
    char b[10];
    NEED(get(ctrl, b, sizeof b) && !memcmp(b, "HelloCtrl", 10));
    return ctrl;
}
/* Ask for a connection, and for a proxy on it. */
static int proxy_connection(int ctrl, int lfd) {
    put(ctrl, "\x01\0\0\0", 4);
    int conn = accept_one(lfd);
    char b[10];
    NEED(get(conn, b, sizeof b) && !memcmp(b, "HelloConn", 10));
    put(conn, "HelloConn", 10);
    put(conn, "\x05\x01", 2);
    return conn;
}

static void test_proxy_target(void) {
    reverse_proxy_client_t c = NULL;
    uint16_t port;
    int lfd, ctrl = proxy_start(&c, &lfd), local = listen_loopback(&port);
    int conn = proxy_connection(ctrl, lfd);
    static const char host[] = "127.0.0.1";
    uint8_t msg[3 + sizeof host - 1 + 2] = {0, 3, sizeof host - 1};
    memcpy(msg + 3, host, sizeof host - 1);
    msg[sizeof msg - 2] = (uint8_t)(port >> 8);
    msg[sizeof msg - 1] = (uint8_t)port;
    put(conn, msg, sizeof msg);
    CHECK(closes(conn, 10000));
    CHECK(!readable(local, 100));
    close(ctrl);
    reverse_proxy_client_free(c);
    close(conn);
    close(local);
    close(lfd);
}

static int slow_conn;
static void *close_later(void *arg) {
    (void)arg;
    usleep(500000);
    shutdown(slow_conn, SHUT_RDWR);
    return NULL;
}

/* The control connection ends while a connection still waits for the device: the client stays until that is over, and calls
   nothing back afterwards. */
static void test_proxy_free(void) {
    reverse_proxy_client_t c = NULL;
    int lfd, ctrl;
    proxy_terminating = 0;
    ctrl = proxy_start(&c, &lfd);
    slow_conn = proxy_connection(ctrl, lfd);
    int second = proxy_connection(ctrl, lfd); /* the later one does not take its place */
    usleep(200000); /* for both to get to their proxy command, where they wait */
    shutdown(second, SHUT_RDWR);
    close(ctrl);
    for (int i = 0; i < 1000 && !__atomic_load_n(&proxy_terminating, __ATOMIC_SEQ_CST); i++) usleep(10000);
    CHECK(proxy_terminating);
    usleep(100000);
    pthread_t t;
    NEED(pthread_create(&t, NULL, close_later, NULL) == 0);
    reverse_proxy_client_free(c);
    __atomic_store_n(&proxy_freed, 1, __ATOMIC_SEQ_CST);
    pthread_join(t, NULL);
    usleep(300000);
    CHECK(!__atomic_load_n(&proxy_late, __ATOMIC_SEQ_CST));
    close(second);
    close(slow_conn);
    close(lfd);
}

/* ---- idevicerestore ---- */

#define IMAGE_SIZE (5 << 19) /* two and a half of the pieces it is sent in */
static uint8_t image_byte(size_t i) { return (uint8_t)(i * 7 + (i >> 8) + (i >> 16)); }

typedef struct { int fd; size_t from, len; int ok; } Reader;
static void *read_image(void *arg) {
    Reader *r = arg;
    uint8_t b[4096];
    r->ok = 1;
    for (size_t done = 0; done < r->len;) {
        size_t n = r->len - done < sizeof b ? r->len - done : sizeof b;
        if (!get(r->fd, b, n)) { r->ok = 0; break; }
        for (size_t i = 0; i < n; i++)
            if (b[i] != image_byte(r->from + done + i)) r->ok = 0;
        done += n;
    }
    return NULL;
}

static int oob_request(asr_client_t asr, ipsw_file_handle_t file, uint64_t offset, uint64_t length) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "OOB Offset", plist_new_uint(offset));
    plist_dict_set_item(d, "OOB Length", plist_new_uint(length));
    rewind(file->file);
    int r = asr_handle_oob_data_request(asr, d, file);
    plist_free(d);
    return r;
}

static void test_asr(void) {
    int s[2];
    NEED(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
    struct idevice_connection_private conn = {.device = &device, .type = CONNECTION_NETWORK, .data = (void *)(uintptr_t)s[0],
                                              .ssl_recv_timeout = (unsigned)-1};
    struct asr_client asr = {.connection = &conn};
    struct ipsw_file_handle file = {.file = tmpfile(), .size = IMAGE_SIZE, .seekable = 1};
    NEED(file.file != NULL);
    for (size_t i = 0; i < IMAGE_SIZE; i++) putc(image_byte(i), file.file);
    NEED(fflush(file.file) == 0);

    static const uint64_t ranges[][2] = {{100, 1000}, {100, IMAGE_SIZE - 100}, {IMAGE_SIZE - 1, 1}};
    for (size_t i = 0; i < sizeof ranges / sizeof *ranges; i++) {
        Reader r = {.fd = s[1], .from = ranges[i][0], .len = ranges[i][1]};
        pthread_t t;
        NEED(pthread_create(&t, NULL, read_image, &r) == 0);
        CHECK(oob_request(&asr, &file, ranges[i][0], ranges[i][1]) == 0);
        pthread_join(t, NULL);
        CHECK(r.ok);
    }
    /* Refused before anything is read. */
    static const uint64_t bad[][2] = {{16, 1ull << 33}, {IMAGE_SIZE - 1, 2}, {IMAGE_SIZE + 1, 0}, {16, UINT64_MAX}, {UINT64_MAX, 16}};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        CHECK(oob_request(&asr, &file, bad[i][0], bad[i][1]) != 0);
        CHECK(ftello(file.file) == 0);
    }
    CHECK(!readable(s[1], 100));
    fclose(file.file);
    close(s[0]);
    close(s[1]);
}

/* Arguments without the volume's identifier are an error. */
static void test_local_policy(void) {
    struct idevicerestore_client_t *c = idevicerestore_client_new();
    NEED(c != NULL);
    plist_t identity = plist_new_dict(), args = plist_new_dict(), tss = NULL;
    CHECK(get_recovery_os_local_policy_tss_response(c, identity, &tss, args) < 0);
    CHECK(tss == NULL);
    plist_dict_set_item(args, "Ap,VolumeUUID", plist_new_string("not one"));
    CHECK(get_recovery_os_local_policy_tss_response(c, identity, &tss, args) < 0);
    CHECK(tss == NULL);
    plist_free(identity);
    plist_free(args);
    idevicerestore_client_free(c);
}

/* A usbmuxd with one device, whose restored goes away once the reverse proxy runs. */
enum { RESTORED_PORT = 62078, MUX_THREADS = 16 };
static int mux_stop, proxy_asked, restored_gone, proxy_ctrl = -1;

static int wait_for(int *flag) {
    for (int i = 0; i < 1000 && !__atomic_load_n(flag, __ATOMIC_SEQ_CST); i++) usleep(10000);
    return __atomic_load_n(flag, __ATOMIC_SEQ_CST);
}
/* Read n bytes that are a plist; NULL if they do not come. */
static plist_t get_plist(int fd, size_t n) {
    NEED(n > 0 && n < 1 << 20);
    char *b = malloc(n);
    plist_t p = NULL;
    NEED(b != NULL);
    if (get(fd, b, n)) plist_from_memory(b, (uint32_t)n, &p, NULL);
    free(b);
    return p;
}
/* Send a header and the plist after it, as one. */
static void put_plist(int fd, const void *header, size_t n, const char *body, uint32_t len) {
    char *b = malloc(n + len);
    NEED(b != NULL);
    memcpy(b, header, n);
    memcpy(b + n, body, len);
    put(fd, b, n + len);
    free(b);
}
static int text_is(plist_t dict, const char *key, const char *want) {
    const char *s = plist_get_string_ptr(plist_dict_get_item(dict, key), NULL);
    return s && !strcmp(s, want);
}

static void serve_restored(int fd) {
    uint32_t len;
    while (get(fd, &len, 4)) {
        plist_t q = get_plist(fd, ntohl(len)), a = plist_new_dict();
        if (!q) { plist_free(a); break; }
        int last = 0;
        if (text_is(q, "Request", "QueryType")) {
            plist_dict_set_item(a, "Type", plist_new_string("com.apple.mobile.restored"));
            plist_dict_set_item(a, "RestoreProtocolVersion", plist_new_uint(15));
        } else if (text_is(q, "QueryKey", "HardwareInfo")) {
            plist_t info = plist_new_dict();
            plist_dict_set_item(info, "UniqueChipID", plist_new_uint(1));
            plist_dict_set_item(a, "HardwareInfo", info);
        } else {
            plist_dict_set_item(a, "Result", plist_new_string("Success"));
            last = text_is(q, "QueryKey", "SavedDebugInfo"); /* the last query before the proxy starts */
        }
        char *xml = NULL;
        uint32_t n = 0;
        plist_to_xml(a, &xml, &n);
        len = htonl(n);
        put_plist(fd, &len, 4, xml, n);
        free(xml);
        plist_free(q);
        plist_free(a);
        if (last) {
            struct linger reset = {.l_onoff = 1, .l_linger = 0};
            NEED(wait_for(&proxy_asked));
            NEED(setsockopt(fd, SOL_SOCKET, SO_LINGER, &reset, sizeof reset) == 0);
            close(fd);
            __atomic_store_n(&restored_gone, 1, __ATOMIC_SEQ_CST);
            return;
        }
    }
    close(fd);
}

static void serve_proxy(int fd) {
    char hello[10];
    uint32_t len;
    NEED(get(fd, hello, sizeof hello) && !memcmp(hello, "BeginCtrl", 10));
    NEED(get(fd, &len, 4)); /* little-endian here */
    plist_free(get_plist(fd, len));
    __atomic_store_n(&proxy_asked, 1, __ATOMIC_SEQ_CST);
    NEED(wait_for(&restored_gone));
    usleep(100000); /* for the reset to arrive */
    plist_t a = plist_new_dict();
    char *bin = NULL;
    plist_dict_set_item(a, "ConnPort", plist_new_uint(1083));
    plist_to_bin(a, &bin, &len);
    put_plist(fd, &len, 4, bin, len);
    free(bin);
    plist_free(a);
    __atomic_store_n(&proxy_ctrl, fd, __ATOMIC_SEQ_CST); /* and it stays open */
}

static void *mux_connection(void *arg) {
    int fd = (int)(intptr_t)arg;
    struct usbmuxd_header h;
    NEED(get(fd, &h, sizeof h) && h.message == MESSAGE_PLIST && h.length > sizeof h);
    plist_t q = get_plist(fd, h.length - sizeof h), a = plist_new_dict();
    NEED(q != NULL);
    uint16_t port = 0;
    if (text_is(q, "MessageType", "ListDevices")) {
        plist_t list = plist_new_array(), d = plist_new_dict(), props = plist_new_dict();
        plist_dict_set_item(props, "DeviceID", plist_new_uint(1));
        plist_dict_set_item(props, "ProductID", plist_new_uint(PID_APPLE_T2_COPROCESSOR));
        plist_dict_set_item(props, "SerialNumber", plist_new_string("TEST"));
        plist_dict_set_item(props, "ConnectionType", plist_new_string("USB"));
        plist_dict_set_item(d, "Properties", props);
        plist_array_append_item(list, d);
        plist_dict_set_item(a, "DeviceList", list);
    } else {
        NEED(text_is(q, "MessageType", "Connect"));
        uint64_t v = 0;
        plist_get_uint_val(plist_dict_get_item(q, "PortNumber"), &v);
        port = ntohs((uint16_t)v);
        plist_dict_set_item(a, "MessageType", plist_new_string("Result"));
        plist_dict_set_item(a, "Number", plist_new_uint(0));
    }
    char *xml = NULL;
    uint32_t n = 0;
    plist_to_xml(a, &xml, &n);
    h.length = (uint32_t)sizeof h + n;
    put_plist(fd, &h, sizeof h, xml, n);
    free(xml);
    plist_free(q);
    plist_free(a);
    if (port == RESTORED_PORT) {
        serve_restored(fd);
    } else if (port == REVERSE_PROXY_DEFAULT_PORT) {
        serve_proxy(fd);
    } else {
        close(fd);
    }
    return NULL;
}

static void *mux_listener(void *arg) {
    int lfd = *(int *)arg, n = 0;
    pthread_t t[MUX_THREADS];
    while (!__atomic_load_n(&mux_stop, __ATOMIC_SEQ_CST)) {
        if (!readable(lfd, 100)) continue;
        NEED(n < MUX_THREADS);
        NEED(pthread_create(&t[n++], NULL, mux_connection, (void *)(intptr_t)accept_one(lfd)) == 0);
    }
    while (n) pthread_join(t[--n], NULL);
    return NULL;
}

/* A restore that cannot be started ends its reverse proxy before the device it uses is freed. */
static void test_restore_start_fails(void) {
    uint16_t port;
    int lfd = listen_loopback(&port);
    char address[32];
    pthread_t t;
    snprintf(address, sizeof address, "127.0.0.1:%u", port);
    NEED(setenv("USBMUXD_SOCKET_ADDRESS", address, 1) == 0);
    NEED(pthread_create(&t, NULL, mux_listener, &lfd) == 0);
    struct idevicerestore_client_t *c = idevicerestore_client_new();
    NEED(c != NULL);
    idevicerestore_set_ecid(c, 1);
    idevicerestore_set_udid(c, "TEST");
    plist_t identity = plist_new_dict();
    CHECK(restore_device(c, identity) == -1);
    int ctrl = __atomic_load_n(&proxy_ctrl, __ATOMIC_SEQ_CST);
    CHECK(ctrl >= 0); /* the proxy did run */
    if (ctrl >= 0) {
        CHECK(closes(ctrl, 2000));
        close(ctrl);
    }
    __atomic_store_n(&mux_stop, 1, __ATOMIC_SEQ_CST);
    pthread_join(t, NULL);
    close(lfd);
    unsetenv("USBMUXD_SOCKET_ADDRESS");
    plist_free(identity);
    idevicerestore_client_free(c);
}

int main(void) {
    char base[] = "/tmp/henge-restore-XXXXXX";
    signal(SIGPIPE, SIG_IGN);
    NEED(mkdtemp(base) != NULL);
    client_init();
    device_init();
    test_addresses();
    test_fetch();
    test_pair_records(base);
    test_client_state();
    test_device_packets();
    test_plist();
    test_plist_service();
    test_proxy_target();
    test_proxy_free();
    test_asr();
    test_local_policy();
    test_restore_start_fails();
    rmdir(base);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("restore bounds: ok\n");
    return 0;
}

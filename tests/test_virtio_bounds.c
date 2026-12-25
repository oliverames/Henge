/* The virtio devices, the guest's network (host/net_slirp.c, host/dns_proxy.c) and the interrupt controller, on rings,
   lengths, addresses and register offsets that do not fit. The guest's driver is played here; nothing is translated
   or run, and the network test needs no more than the host's own loopback. */
#include <arpa/inet.h>
#include <dns_sd.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include "dns_proxy.h"
#include "net_slirp.h"
#include "virtio_balloon.h"
#include "virtio_blk.h"
#include "virtio_input.h"
#include "virtio_net.h"
#include "virtio_snd.h"
#include "virtio_usb.h"
#include "vmapple.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define RAM_SIZE (32ull << 20)
#define QSIZE 64
enum {
    DESC = VMAPPLE_MEM + 0x10000, AVAIL = VMAPPLE_MEM + 0x11000, USED = VMAPPLE_MEM + 0x12000,
    BUFFER = VMAPPLE_MEM + 0x20000, HEADER = VMAPPLE_MEM + 0x30000, STATUS = VMAPPLE_MEM + 0x31000,
    LARGE = VMAPPLE_MEM + 0x1000000, /* the second half of RAM */
};
#define LARGE_SIZE (16u << 20)
#define F_NEXT 1
#define F_WRITE 2

static HvMachine m;
static HvPcie *bus;
static uint8_t *mem;

static uint8_t *ram(uint64_t pa) { return mem + (pa - VMAPPLE_MEM); }
static void wr(HvVirtio *v, uint64_t off, uint64_t val, unsigned size) { v->pci.bar_write(&v->pci, 4, off, val, size); }
static void kick(HvVirtio *v, int q) { wr(v, 0x3000 + 4u * (unsigned)q, (uint64_t)q, 2); }

/* Reset the device and give it one queue with these rings, all of them empty. */
static void start(HvVirtio *v, int q, uint64_t desc, uint64_t avail, uint64_t used) {
    memset(ram(DESC), 0, 0x3000);
    wr(v, 0x14, 0, 1);
    wr(v, 0x16, (uint64_t)q, 2);
    wr(v, 0x18, QSIZE, 2);
    wr(v, 0x20, desc, 8);
    wr(v, 0x28, avail, 8);
    wr(v, 0x30, used, 8);
    wr(v, 0x1c, 1, 2);
    wr(v, 0x14, 1 | 2 | 8 | 4, 1);
}

static void put_desc(int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint8_t *d = ram(DESC) + 16 * i;
    memcpy(d, &addr, 8);
    memcpy(d + 8, &len, 4);
    memcpy(d + 12, &flags, 2);
    memcpy(d + 14, &next, 2);
}

static uint16_t rd16(uint64_t pa) {
    uint16_t v;
    memcpy(&v, ram(pa), 2);
    return v;
}
static void wr16(uint64_t pa, uint16_t v) { memcpy(ram(pa), &v, 2); }
static void offer(uint16_t head) {
    uint16_t idx = rd16(AVAIL + 2);
    wr16(AVAIL + 4 + 2 * (idx % QSIZE), head);
    wr16(AVAIL + 2, (uint16_t)(idx + 1));
}

static const char *running = "";
static void out_of_time(int sig) {
    (void)sig;
    (void)!write(2, "FAIL: no end to ", 16);
    (void)!write(2, running, strlen(running));
    (void)!write(2, "\n", 1);
    _exit(1);
}

/* ---- rings ---- */

/* With the used ring on top of the available ring, each completion makes one more element available. */
static void test_shared_ring(HvVirtio *v, int q, const char *name) {
    running = name;
    start(v, q, DESC, AVAIL, AVAIL);
    put_desc(0, 0, 0, v->pci.config[2] == 0x00 && v->pci.config[3] == 0x1a ? F_NEXT : 0, 0); /* disks: chains without an end */
    put_desc(1, 0, 0, v->pci.config[2] == 0x00 && v->pci.config[3] == 0x1a ? F_NEXT : 0, 1);
    offer(0);
    kick(v, q);
    if (v->q[q].last_avail < 1 || v->q[q].last_avail > QSIZE) {
        fprintf(stderr, "FAIL: %s took %u elements for one notify\n", name, v->q[q].last_avail);
        failures++;
    }
    running = "the test after it";
}

static void test_ring_addresses(HvVirtioNet *net) {
    HvVirtio *v = &net->vio;
    uint64_t frames = net->tx_frames;
    /* 13: the index then lies across a 16-byte boundary. */
    const uint64_t rings[][3] = {{DESC, AVAIL + 13, USED}, {DESC, AVAIL + 1, USED}, {DESC, AVAIL, USED + 2}, {DESC + 8, AVAIL, USED}};
    for (int i = 0; i < 4; i++) {
        start(v, 1, rings[i][0], rings[i][1], rings[i][2]);
        wr16(rings[i][1] + 2, 1);
        kick(v, 1);
        CHECK(net->tx_frames == frames);
    }
    start(v, 1, DESC, AVAIL, USED);
    offer(0);
    kick(v, 1);
    CHECK(net->tx_frames == frames + 1);
    CHECK(rd16(USED + 2) == 1);
}

static void test_index_too_far(HvVirtioNet *net) {
    HvVirtio *v = &net->vio;
    uint64_t frames = net->tx_frames;
    start(v, 1, DESC, AVAIL, USED);
    wr16(AVAIL + 2, 1000);
    kick(v, 1);
    CHECK(net->tx_frames == frames);
    wr16(AVAIL + 2, QSIZE); /* a full ring is not too far */
    for (int i = 0; i < QSIZE; i++) wr16(AVAIL + 4 + 2 * (uint64_t)i, (uint16_t)i);
    kick(v, 1);
    CHECK(net->tx_frames == frames + QSIZE);
    CHECK(rd16(USED + 2) == QSIZE);
}

/* ---- the disk ---- */

static void disk_header(uint32_t type) {
    struct { uint32_t type, reserved; uint64_t sector; } h = {type, 0, 0};
    memcpy(ram(HEADER), &h, sizeof h);
}

/* A read of `segments` times 16 MB, all into the same memory: descriptors from `at`, status byte `n`. */
static void large_read(int at, int segments, int n) {
    put_desc(at, HEADER, 16, F_NEXT, (uint16_t)(at + 1));
    for (int i = 1; i <= segments; i++) put_desc(at + i, LARGE, LARGE_SIZE, F_NEXT | F_WRITE, (uint16_t)(at + i + 1));
    put_desc(at + segments + 1, STATUS + (uint64_t)n, 1, F_WRITE, 0);
    ram(STATUS)[n] = 0xff;
    offer((uint16_t)at);
}

static void test_disk_limits(HvVirtioBlk *b) {
    HvVirtio *v = &b->vio;
    disk_header(0);
    start(v, 0, DESC, AVAIL, USED);
    large_read(0, 17, 0); /* 272 MB: the disk has as much, one request may not move it */
    kick(v, 0);
    hv_virtio_blk_drain(b);
    CHECK(rd16(USED + 2) == 1);
    CHECK(ram(STATUS)[0] == 1);

    /* Eight reads of 64 MB: only four are taken before one has finished, and then the rest. */
    start(v, 0, DESC, AVAIL, USED);
    for (int i = 0; i < 8; i++) large_read(i * 6, 4, i);
    kick(v, 0);
    CHECK(b->submitted - b->published == 4);
    for (int i = 0; i < 8; i++) hv_virtio_blk_drain(b);
    CHECK(rd16(USED + 2) == 8);
    for (int i = 0; i < 8; i++) CHECK(ram(STATUS)[i] == 0);
}

/* A request offered while the workers are away stays in the guest's ring, and is done once they are back. */
static void test_disk_pause(HvVirtioBlk *b) {
    HvVirtio *v = &b->vio;
    disk_header(0);
    start(v, 0, DESC, AVAIL, USED);
    hv_virtio_blk_stop(b);
    put_desc(0, HEADER, 16, F_NEXT, 1);
    put_desc(1, BUFFER, 512, F_NEXT | F_WRITE, 2);
    put_desc(2, STATUS, 1, F_WRITE, 0);
    ram(STATUS)[0] = 0xff;
    offer(0);
    kick(v, 0);
    CHECK(hv_virtio_blk_idle(b));
    CHECK(rd16(USED + 2) == 0);
    CHECK(hv_virtio_blk_start(b) == 0);
    hv_virtio_blk_poll(b);
    hv_virtio_blk_drain(b);
    CHECK(rd16(USED + 2) == 1);
    CHECK(ram(STATUS)[0] == 0);
}

/* The ranges of one discard cover the disk once at most. */
static void test_discard_limits(HvVirtioBlk *b) {
    HvVirtio *v = &b->vio;
    struct { uint64_t sector; uint32_t sectors, flags; } whole = {0, (uint32_t)(b->disk->size / 512), 0};
    disk_header(11);
    memcpy(ram(BUFFER), &whole, 16);
    memcpy(ram(BUFFER) + 16, &whole, 16);
    for (int ranges = 1; ranges <= 2; ranges++) {
        start(v, 0, DESC, AVAIL, USED);
        v->driver_features |= 1ull << 13;
        put_desc(0, HEADER, 16, F_NEXT, 1);
        put_desc(1, BUFFER, 16u * (unsigned)ranges, F_NEXT, 2);
        put_desc(2, STATUS, 1, F_WRITE, 0);
        ram(STATUS)[0] = 0xff;
        offer(0);
        kick(v, 0);
        hv_virtio_blk_drain(b);
        CHECK(ram(STATUS)[0] == (ranges == 1 ? 0 : 1));
    }
}

/* A discard counts as the whole disk while it is queued, whatever its ranges name: eight on a 64 MB disk, one sector
   each, are taken four at a time. */
static void test_queued_discards(HvVirtioBlk *b) {
    HvVirtio *v = &b->vio;
    struct { uint64_t sector; uint32_t sectors, flags; } one = {0, 1, 0};
    memcpy(ram(BUFFER), &one, 16);
    for (int type = 11; type <= 13; type += 2) { /* discard, write zeroes */
        disk_header((uint32_t)type);
        start(v, 0, DESC, AVAIL, USED);
        v->driver_features |= 1ull << 13 | 1ull << 14;
        for (int i = 0; i < 8; i++) {
            put_desc(3 * i, HEADER, 16, F_NEXT, (uint16_t)(3 * i + 1));
            put_desc(3 * i + 1, BUFFER, 16, F_NEXT, (uint16_t)(3 * i + 2));
            put_desc(3 * i + 2, STATUS + (uint64_t)i, 1, F_WRITE, 0);
            ram(STATUS)[i] = 0xff;
            offer((uint16_t)(3 * i));
        }
        kick(v, 0);
        CHECK(b->submitted - b->published == 4);
        for (int i = 0; i < 8; i++) hv_virtio_blk_drain(b);
        CHECK(rd16(USED + 2) == 8);
        CHECK(b->queued_bytes == 0);
        for (int i = 0; i < 8; i++) CHECK(ram(STATUS)[i] == 0);
    }
}

static int make_disk(HvDisk *d, uint64_t size) {
    const char *dir = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof path, "%s/henge-virtio-XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path);
    if (fd < 0) return -1;
    int bad = ftruncate(fd, (off_t)size) != 0 || hv_disk_open(d, path, 0, 0) != 0;
    close(fd);
    unlink(path);
    return bad ? -1 : 0;
}

/* ---- the network ---- */

/* The system's resolver, replaced: no lookup starts, so every query the proxy takes is handed back. */
DNSServiceErrorType DNSServiceQueryRecord(DNSServiceRef *ref, DNSServiceFlags flags, uint32_t interface, const char *name,
                                          uint16_t type, uint16_t cls, DNSServiceQueryRecordReply callback, void *context) {
    (void)ref, (void)flags, (void)interface, (void)name, (void)type, (void)cls, (void)callback, (void)context;
    return kDNSServiceErr_Unknown;
}

static _Atomic uint32_t handed_back;
static void take_back(const uint8_t *frame, uint32_t len, int to_guest) {
    (void)frame;
    if (!to_guest) atomic_store(&handed_back, len);
}

static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8), p[1] = (uint8_t)v; }

/* An Ethernet frame with a UDP datagram from the guest; `extra` is added to the IP length only. Returns its length. */
static uint32_t udp_frame(uint8_t *f, const char *to, unsigned port, const void *data, unsigned len, unsigned extra) {
    static const uint8_t macs[12] = {0x52, 0x55, 10, 0, 2, 2, 2, 0, 0, 0x12, 0x34, 0x56};
    unsigned iplen = 20 + 8 + len + extra;
    memcpy(f, macs, 12);
    f[12] = 0x08, f[13] = 0;
    uint8_t *ip = f + 14, *udp = ip + 20;
    memset(ip, 0, 28);
    ip[0] = 0x45, ip[8] = 64, ip[9] = 17;
    put16(ip + 2, iplen);
    inet_pton(AF_INET, "10.0.2.15", ip + 12);
    inet_pton(AF_INET, to, ip + 16);
    uint32_t sum = 0;
    for (int i = 0; i < 20; i += 2) sum += (uint32_t)(ip[i] << 8 | ip[i + 1]);
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    put16(ip + 10, ~sum & 0xffff);
    put16(udp, 5000);
    put16(udp + 2, port);
    put16(udp + 4, 8 + len);
    memcpy(udp + 8, data, len);
    memset(udp + 8 + len, 0x41, extra);
    return 14 + iplen;
}

static void test_dns_lengths(void) {
    static const uint8_t query[] = {0, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 4, 't', 'e', 's', 't', 0, 0, 1, 0, 1};
    static uint8_t frame[2048];
    hv_knob[HV_K_DNSPROXY] = 1;
    hv_dns_proxy_start();
    uint32_t len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 0);
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 1);
    for (int i = 0; i < 5000 && !atomic_load(&handed_back); i++) usleep(1000);
    CHECK(atomic_load(&handed_back) == len);
    len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 1000); /* a packet longer than its datagram */
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 0);
    len = udp_frame(frame, "10.0.2.3", 53, query, sizeof query, 1);
    CHECK(hv_dns_proxy_take(frame, len, take_back) == 0);
    hv_dns_proxy_stop();
}

/* What listens on the host's 127.0.0.1 hears nothing from the guest. */
static void test_host_loopback(HvVirtioNet *net) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof at;
    if (s < 0 || bind(s, (struct sockaddr *)&at, sizeof at) != 0 || getsockname(s, (struct sockaddr *)&at, &n) != 0) {
        printf("no loopback socket here: host loopback not tested\n");
        if (s >= 0) close(s);
        return;
    }
    if (hv_net_attach(&m, net) != 0) {
        CHECK(!"the network starts");
        close(s);
        return;
    }
    start(&net->vio, 0, DESC, AVAIL, USED);
    for (int i = 0; i < 8; i++) {
        put_desc(i, BUFFER + 0x800 * (uint64_t)i, 0x800, F_WRITE, 0);
        offer((uint16_t)i);
    }
    static const char *const to[] = {"10.0.2.2", "255.255.255.255", "127.0.0.1", "0.0.0.0"};
    uint8_t frame[128];
    for (int i = 0; i < 4; i++) net->transmit(net->opaque, frame, udp_frame(frame, to[i], ntohs(at.sin_port), "hello", 5, 0));
    /* Then an ARP request for the gateway. Frames are handled in order: once anything comes back, so were the first. */
    static const uint8_t arp[60] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 2, 0, 0, 0x12, 0x34, 0x56, 8, 6, 0, 1, 8, 0, 6, 4, 0, 1,
                                    2, 0, 0, 0x12, 0x34, 0x56, 10, 0, 2, 15, 0, 0, 0, 0, 0, 0, 10, 0, 2, 2};
    net->transmit(net->opaque, arp, sizeof arp);
    int arp_answered = 0;
    for (int i = 0; i < 5000 && !arp_answered; i++) {
        usleep(1000);
        hv_net_poll();
        for (int k = 0; k < rd16(USED + 2) && k < 8; k++) {
            const uint8_t *f = ram(BUFFER) + 0x800 * k + 12;
            if (f[12] == 8 && f[13] == 6 && f[21] == 2) arp_answered = 1; /* buffers are used in the order they were offered */
        }
    }
    CHECK(arp_answered);
    struct pollfd p = {.fd = s, .events = POLLIN};
    CHECK(poll(&p, 1, 300) == 0);
    hv_net_detach();
    close(s);
}

/* ---- the interrupt controller ---- */

static void test_gic_routes(HvGic *g) {
    uint64_t before[sizeof g->spi_on / 8], v = 3;
    memcpy(before, g->spi_on, sizeof before);
    HvGicCpu cpu = g->cpu[0];
    CHECK(hv_phys_write(&m, VMAPPLE_GIC_DIST + 0x6000 + 8 * (HV_GIC_NUM_IRQS - 1), &v, 8) == 0);
    CHECK(g->route[HV_GIC_NUM_IRQS - 1] == 3); /* the last SPI's */
    for (uint64_t off = 0x6000 + 8 * HV_GIC_NUM_IRQS; off < 0x6000 + 8 * HV_GIC_NUM_IRQS + 0x200; off += 8) {
        v = ~0ull;
        hv_phys_write(&m, VMAPPLE_GIC_DIST + off, &v, 8);
        hv_phys_read(&m, VMAPPLE_GIC_DIST + off, &v, 8);
        CHECK(v == 0);
    }
    CHECK(!memcmp(before, g->spi_on, sizeof before));
    CHECK(!memcmp(&cpu, &g->cpu[0], sizeof cpu));
}

int main(void) {
    signal(SIGALRM, out_of_time);
    alarm(60); /* a ring that never ends fails here; the whole test takes a few seconds */
    if (hv_machine_init(&m, 4 << 20) != 0) {
        fprintf(stderr, "no machine\n");
        return 1;
    }
    mem = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    static HvDisk large, middle, small;
    if (mem == MAP_FAILED || hv_machine_add_ram(&m, VMAPPLE_MEM, RAM_SIZE, mem, 0) != 0 ||
        make_disk(&large, 320ull << 20) != 0 || make_disk(&middle, 64 << 20) != 0 ||
        make_disk(&small, 64 << 10) != 0) { /* files without data: they take no room */
        fprintf(stderr, "no guest memory or disk\n");
        return 1;
    }
    HvGic *gic = hv_gicv3_create(&m, VMAPPLE_GIC_DIST, VMAPPLE_GIC_REDIST);
    bus = hv_pcie_create(&m, gic, VMAPPLE_PCIE_ECAM, 0x10000000, VMAPPLE_PCIE_MMIO, 0x1fff0000, 32 + VMAPPLE_IRQ_PCIE);
    static const uint8_t mac[6] = {2, 0, 0, 0x12, 0x34, 0x56};
    HvVirtioNet *net = hv_virtio_net_create(&m, bus, mac);
    HvVirtioInput *keyboard = hv_virtio_input_create(&m, bus, HV_VINPUT_KEYBOARD);
    HvVirtioSnd *sound = hv_virtio_snd_create(&m, bus);
    HvVirtioBalloon *balloon = hv_virtio_balloon_create(&m, bus, mem, VMAPPLE_MEM, RAM_SIZE, -1);
    HvVirtioUsb *usb = hv_virtio_usb_create(&m, bus);
    HvVirtioBlk *root = hv_virtio_blk_create(&m, bus, &large, HV_VBLK_ROOT), *aux = hv_virtio_blk_create(&m, bus, &small, HV_VBLK_AUX);
    HvVirtioBlk *aux64 = hv_virtio_blk_create(&m, bus, &middle, HV_VBLK_AUX);
    if (!root || !aux || !aux64) {
        fprintf(stderr, "no disk workers\n");
        return 1;
    }

    test_gic_routes(gic);
    test_ring_addresses(net);
    test_index_too_far(net);
    test_disk_limits(root);
    test_disk_pause(root);
    test_discard_limits(aux);
    test_queued_discards(aux64);
    test_dns_lengths();
    test_host_loopback(net);
    test_shared_ring(&net->vio, 1, "network transmit");
    test_shared_ring(&keyboard->vio, 1, "keyboard status");
    test_shared_ring(&sound->vio, 0, "sound control");
    test_shared_ring(&sound->vio, 3, "sound capture");
    test_shared_ring(&balloon->vio, 0, "balloon inflate");
    test_shared_ring(&balloon->vio, 1, "balloon deflate");
    test_shared_ring(&usb->vio, 1, "USB responses");
    test_shared_ring(&aux->vio, 0, "disk");

    hv_virtio_blk_destroy(root);
    hv_virtio_blk_destroy(aux);
    hv_virtio_blk_destroy(aux64);
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures != 0;
}

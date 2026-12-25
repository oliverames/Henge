/* Random guest input to every device of the virtual Mac, built with sanitizers (make test-devices-random).

     fuzz_devices [first seed [seeds [operations per seed [seconds]]]]

   Each seed gets a new board and runs a fixed number of operations: register accesses anywhere, and small drivers that
   set a device up as macOS does and then vary the fields. Seeds 0: until the time is up; seconds 0: no limit.

     HV_RANDOM_RACE=0      no second thread changing guest memory under the devices, and device work is waited for, so a
                           seed does the same thing again (timers and the GPU's own timing apart)
     HV_RANDOM_ONLY=a,b    only these drivers: mmio virtio xhci pvg bdif aes metallib tick host gic
     HV_RANDOM_GPU=1       also the graphics driver, pvg, outside CI. It uses the Mac's own GPU, so run it only on a Mac that
                           nobody is using. Without this and without CI in the environment, pvg is left out and nothing
                           here uses Metal
     HV_RANDOM_VERBOSE=1   the devices' messages as they come; otherwise the last of them, after a failure
     HV_RANDOM_STALL=N     seconds without progress that count as a hang (default 30)

   Guest RAM and the ROM have inaccessible memory on both sides: devices/vmapple.c is built with mmap and munmap renamed
   to the two functions below. */
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <sanitizer/common_interface_defs.h>

#include "fuzz_pipelines.h"
#include "metallib.h"
#include "pvg_lite.h"
#include "vmapple.h"

#define RAM_SIZE (64ull << 20)
#define RAM_END (VMAPPLE_MEM + RAM_SIZE)
#define GUARD (256ull << 20)
#define COUNT(a) (sizeof(a) / sizeof(a)[0])

static HvMachine m;
static HvCpu cpu;
static HvVmapple board;
static HvDisk root_disk, aux_disk;

/* ---- options and reporting ---- */

/* Allocations past 2 GB fail, as they would on a phone. */
const char *__asan_default_options(void);
const char *__asan_default_options(void) {
    return "allocator_may_return_null=1:max_allocation_size_mb=2048:handle_abort=1:detect_leaks=0:quarantine_size_mb=64";
}
const char *__ubsan_default_options(void);
const char *__ubsan_default_options(void) { return "print_stacktrace=1"; }

static int report_fd = 2, log_fd = -1;
static uint64_t seed;
static const char *_Atomic doing = "start"; /* the driver running now */
static _Atomic uint64_t steps;
static pthread_t main_thread;

static void say(const char *format, ...) {
    char line[256];
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(line, sizeof line, format, ap);
    va_end(ap);
    if (n > 0) write(report_fd, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

/* After a report: which seed, and the end of what the devices said. */
static void on_death(void) {
    say("\nfuzz_devices: failed at seed %llu, operation %llu (%s)\n", (unsigned long long)seed,
        (unsigned long long)atomic_load(&steps), atomic_load(&doing));
    if (log_fd < 0) return;
    static char tail[4096];
    off_t size = lseek(log_fd, 0, SEEK_END), from = size > (off_t)sizeof tail ? size - (off_t)sizeof tail : 0;
    ssize_t n = pread(log_fd, tail, sizeof tail, from);
    if (n <= 0) return;
    say("last messages:\n"), write(report_fd, tail, (size_t)n);
    /* Metal's reason for ending the process, again at the very end: it is several lines, the last ones it wrote */
    char *why = NULL;
    for (char *at = tail; (at = memmem(at, (size_t)(tail + n - at), "failed assertion", 16)); at++) why = at;
    if (!why) return;
    while (why > tail && why[-1] != '\n') why--;
    size_t rest = (size_t)(tail + n - why);
    say("\nstopped by: "), write(report_fd, why, rest < 600 ? rest : 600), say("\n");
}

static double now(void) { return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC) * 1e-9; }

/* A device that never returns: its thread is made to abort, which prints where it was. */
static void *watchdog(void *arg) {
    double limit = *(double *)arg, since = now();
    uint64_t last = 0;
    for (;;) {
        usleep(200000);
        uint64_t at = atomic_load(&steps);
        if (at != last) last = at, since = now();
        if (now() - since < limit) continue;
        say("fuzz_devices: no progress for %.0f s at seed %llu, operation %llu (%s)\n", limit, (unsigned long long)seed,
            (unsigned long long)at, atomic_load(&doing));
        char command[80]; /* every thread's stack: the one that waits is not the one that is stuck */
        snprintf(command, sizeof command, "/usr/bin/sample %d 1 -file /dev/stdout >&%d 2>&1", getpid(), report_fd);
        system(command);
        pthread_kill(main_thread, SIGABRT);
        sleep(30);
        _exit(1);
    }
    return NULL;
}

/* ---- guarded memory for devices/vmapple.c ---- */

void *fuzz_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
int fuzz_munmap(void *addr, size_t len);

void *fuzz_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
    (void)addr;
    uint8_t *base = mmap(NULL, len + 2 * GUARD, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (base == MAP_FAILED) return MAP_FAILED;
    return mmap(base + GUARD, len, prot, flags | MAP_FIXED, fd, off);
}

int fuzz_munmap(void *addr, size_t len) { return munmap((uint8_t *)addr - GUARD, len + 2 * GUARD); }

/* ---- random values ---- */

typedef struct { uint64_t s; } Rng;

static uint64_t rng_next(Rng *r) { /* splitmix64 */
    uint64_t z = (r->s += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static Rng rng;
static uint64_t r64(void) { return rng_next(&rng); }
static uint32_t below(uint32_t n) { return (uint32_t)((r64() >> 32) * n >> 32); }
static int one_in(uint32_t n) { return below(n) == 0; }
#define PICK(...) ({ static const uint64_t c_[] = {__VA_ARGS__}; c_[below(COUNT(c_))]; })

static uint64_t odd_value(Rng *r) {
    uint64_t x = rng_next(r);
    uint32_t k = (uint32_t)(x >> 32) & 0xff;
    switch (x & 15) {
    case 0: return 0;
    case 1: return 1;
    case 2: return k;
    case 3: return ~0ull;
    case 4: return 0xffffffffull - (k & 31);
    case 5: return 0x7fffffffull + (k & 3);
    case 6: return 0x7fffffffffffffffull + (k & 3);
    case 7: return VMAPPLE_MEM + (rng_next(r) % RAM_SIZE & ~15ull);
    case 8: return RAM_END - k;
    case 9: return RAM_END - (1ull << (k % 16));
    case 10: return RAM_SIZE - (k & 15);
    case 11: return 1ull << (k & 63);
    case 12: return (1ull << (k & 63)) - 1;
    case 13: return 0ull - k;
    case 14: return (RAM_END >> 14) - (k & 3); /* a page number */
    default: return rng_next(r);
    }
}
static uint64_t odd(void) { return odd_value(&rng); }

/* v, and now and then something else. */
static uint64_t mostly(uint64_t v) { return one_in(48) ? odd() : v; }

/* ---- guest memory ---- */

/* The words written last, for the second thread to change while the devices read them. */
#define RECENT 256
static _Atomic uint32_t recent[RECENT]; /* offset in RAM + 1 */
static uint32_t nrecent;

static uint8_t *ram(uint64_t pa) { return board.ram + (pa - VMAPPLE_MEM); }

static void put(uint64_t pa, const void *from, uint32_t len) {
    if (pa < VMAPPLE_MEM || pa > RAM_END || len > RAM_END - pa) return;
    memcpy(ram(pa), from, len);
    for (uint32_t i = 0; i < len && i < 256; i += 4)
        atomic_store_explicit(&recent[nrecent++ % RECENT], (uint32_t)((pa + i - VMAPPLE_MEM) & ~3ull) + 1, memory_order_relaxed);
}
static void put16(uint64_t pa, uint16_t v) { put(pa, &v, 2); }
static void put32(uint64_t pa, uint32_t v) { put(pa, &v, 4); }
static void put64(uint64_t pa, uint64_t v) { put(pa, &v, 8); }
static uint32_t get32(uint64_t pa) {
    uint32_t v;
    memcpy(&v, ram(pa), 4);
    return v;
}

static uint64_t rd(uint64_t pa, unsigned size) {
    uint64_t v = 0;
    hv_phys_read(&m, pa, &v, size);
    return v;
}
static void wr(uint64_t pa, uint64_t v, unsigned size) { hv_phys_write(&m, pa, &v, size); }

static _Atomic int racing;
static int race = 1;

/* Changes a recent word for a moment, then puts it back unless something else was written: the drivers' structures stay
   mostly right, and a device that reads a field twice can see two values. */
static void *racer(void *arg) {
    Rng r = {*(uint64_t *)arg ^ 0x5eed};
    int calm = *(uint64_t *)arg & 1; /* every other seed, so that more of the work gets through */
    while (atomic_load_explicit(&racing, memory_order_relaxed)) {
        uint32_t at = atomic_load_explicit(&recent[rng_next(&r) % RECENT], memory_order_relaxed);
        if (at) {
            uint32_t *w = (uint32_t *)(board.ram + at - 1), was = __atomic_load_n(w, __ATOMIC_RELAXED);
            uint64_t x = rng_next(&r);
            uint32_t to = x & 1 ? (uint32_t)odd_value(&r) : x & 2 ? was ^ 1u << (x >> 8 & 31) : was + (uint32_t)(x >> 8 & 0xff) - 128;
            __atomic_store_n(w, to, __ATOMIC_RELEASE);
            for (uint32_t n = x >> 32 & 1023; n; n--) __asm__ volatile("isb");
            __atomic_compare_exchange_n(w, &to, was, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
        if (!(rng_next(&r) & (calm ? 3 : 255))) usleep(50);
    }
    return NULL;
}

/* Where each driver keeps its things. */
#define VQ_AT (VMAPPLE_MEM + (1ull << 20))    /* 64 KB a queue */
#define VBUF_AT (VMAPPLE_MEM + (4ull << 20))
#define VBUF_SIZE (4u << 20)
#define XHCI_AT (VMAPPLE_MEM + (8ull << 20))
#define MISC_AT (VMAPPLE_MEM + (10ull << 20)) /* bdif and AES */
#define PVG_AT (VMAPPLE_MEM + (16ull << 20))
#define FREE_AT (VMAPPLE_MEM + (48ull << 20)) /* the balloon's pages */

static uint64_t vbuf(uint32_t len) { return VBUF_AT + below(VBUF_SIZE - (len < VBUF_SIZE / 2 ? len : VBUF_SIZE / 2)); }

/* A buffer of len bytes: usually one that fits, sometimes against or past the end of RAM or not RAM at all. */
static uint64_t buffer_at(uint64_t good, uint64_t len) {
    if (!one_in(24)) return good;
    switch (below(6)) {
    case 0: return RAM_END - len;
    case 1: return RAM_END - len + 1 + below(64);
    case 2: return VMAPPLE_MEM - below(64);
    case 3: return VMAPPLE_FIRMWARE + (1 << 20) - below(128);
    case 4: return m.mmio[below((uint32_t)m.nmmio)].pa;
    default: return odd();
    }
}
static uint32_t length_of(uint32_t good) { return one_in(24) ? (uint32_t)odd() : good; }

/* ---- any register ---- */

static uint64_t bars[32], bar_sizes[32];
static uint32_t nbars;

static void op_mmio(void) {
    const HvMmio *r = &m.mmio[below((uint32_t)m.nmmio)];
    if (r->pa == VMAPPLE_PVPANIC && !one_in(32)) return; /* searches all of RAM */
    for (int n = 1 + (int)below(6); n > 0; n--) {
        unsigned size = 1u << below(4);
        uint64_t off;
        switch (below(6)) {
        case 0: off = r64() % r->size; break;
        case 1: off = r->size - 1 - below(64) % r->size; break;
        case 2: off = below(0x100); break;
        case 3: off = 0x1000 * below(16) + below(0x80); break;
        case 4: off = below(0x3000); break;
        default: off = below(16) * 0x10000ull + 0x400 + below(0x20); break;
        }
        if (r->pa == VMAPPLE_PCIE_ECAM && !one_in(8)) off = (uint64_t)below(32) << 15 | below(0x100);
        if (r->pa == VMAPPLE_PCIE_MMIO && nbars && !one_in(8)) {
            uint32_t b = below(nbars);
            off = bars[b] - r->pa + (one_in(3) ? below((uint32_t)bar_sizes[b]) : below(5) * 0x1000 + below(0x80));
        }
        uint64_t pa = (r->pa + off % r->size) & ~(uint64_t)(size - 1);
        if (one_in(2)) rd(pa, size);
        else wr(pa, odd(), size);
    }
}

/* ---- virtio ---- */

enum { V_AUX, V_ROOT, V_NET, V_BALLOON, V_KEYBOARD, V_MOUSE, V_SND, V_VUSB, V_DEVICES };
static const struct { uint16_t vendor, device; uint8_t nth, queues; } vids[V_DEVICES] = {
    {0x106b, 0x1a00, 0, 1}, {0x106b, 0x1a00, 1, 1}, {0x1af4, 0x1041, 0, 2}, {0x1af4, 0x1045, 0, 2},
    {0x1af4, 0x1052, 0, 2}, {0x1af4, 0x1052, 1, 2}, {0x1af4, 0x1059, 0, 4}, {0x106b, 0x1a01, 0, 2},
};
typedef struct { uint64_t desc, avail, used; uint16_t size, idx; } Queue;
static struct { uint64_t cfg, bar; Queue q[4]; } vdev[V_DEVICES];

static uint64_t pci_find(uint16_t vendor, uint16_t device, int nth) {
    for (uint64_t s = 0; s < 32; s++)
        if (rd(VMAPPLE_PCIE_ECAM + (s << 15), 4) == ((uint32_t)device << 16 | vendor) && nth-- == 0) return VMAPPLE_PCIE_ECAM + (s << 15);
    return 0;
}

static void pci_place(uint64_t cfg, int reg, uint64_t bar) {
    wr(cfg + 0x10 + 4u * (unsigned)reg, bar, 4);
    wr(cfg + 0x14 + 4u * (unsigned)reg, 0, 4);
    wr(cfg + 4, 6, 2);
}

static void virtio_setup(int d) {
    uint64_t bar = vdev[d].bar;
    if (!bar) return;
    pci_place(vdev[d].cfg, 4, bar);
    wr(bar + 0x14, 0, 1);
    wr(bar + 0x14, 3, 1);
    wr(bar + 0x08, 0, 4), wr(bar + 0x0c, one_in(3) ? r64() : 0xffffffff, 4);
    wr(bar + 0x08, 1, 4), wr(bar + 0x0c, mostly(1), 4);
    wr(bar + 0x14, 11, 1);
    for (int i = 0; i < vids[d].queues; i++) {
        Queue *q = &vdev[d].q[i];
        uint64_t at = VQ_AT + (uint64_t)(d * 4 + i) * 0x10000;
        q->size = (uint16_t)(2u << below(10));
        q->desc = at, q->avail = at + 0x4000, q->used = at + 0x8000, q->idx = 0;
        if (one_in(40)) q->desc = RAM_END - 16ull * q->size;
        if (one_in(40)) q->avail = RAM_END - 4 - 2ull * q->size;
        if (one_in(40)) q->used = RAM_END - 4 - 8ull * q->size;
        put32(q->avail, 0), put32(q->used, 0);
        wr(bar + 0x16, (uint64_t)i, 2);
        wr(bar + 0x18, mostly(q->size), 2);
        wr(bar + 0x20, mostly(q->desc), 8);
        wr(bar + 0x28, mostly(q->avail), 8);
        wr(bar + 0x30, mostly(q->used), 8);
        wr(bar + 0x1c, 1, 2);
    }
    wr(bar + 0x14, 15, 1);
}

typedef struct { uint64_t at; uint32_t len; int write; } Seg;

static uint64_t v_put(Seg *s, uint32_t *n, const void *data, uint32_t len, int write) {
    uint64_t at = vbuf(len);
    if (data) put(at, data, len);
    s[(*n)++] = (Seg){buffer_at(at, len), length_of(len), write};
    return at;
}

/* len bytes in up to four pieces */
static void v_pieces(Seg *s, uint32_t *n, uint32_t len, int write) {
    for (uint32_t k = below(4); k && len > 1; k--) {
        uint32_t part = 1 + below(len);
        v_put(s, n, NULL, part, write);
        len -= part;
    }
    v_put(s, n, NULL, len, write);
}

static uint32_t snd_step;

static uint32_t virtio_request(int d, int q, Seg *s) {
    uint32_t n = 0;
    switch (d) {
    case V_AUX: case V_ROOT: {
        struct { uint32_t type, pad; uint64_t sector; } h = {(uint32_t)PICK(0, 0, 0, 1, 1, 1, 4, 8, 11, 13, 0x10000), 0, 0};
        uint64_t sectors = (d == V_AUX ? aux_disk.size : root_disk.size) / 512;
        h.sector = one_in(6) ? sectors - below(4) : mostly(below((uint32_t)sectors));
        if (one_in(64)) h.type = (uint32_t)odd();
        v_put(s, &n, &h, 16, 0);
        if (h.type == 11 || h.type == 13) {
            struct { uint64_t sector; uint32_t count, flags; } range[4];
            uint32_t k = 1 + below(4);
            for (uint32_t i = 0; i < k; i++) {
                range[i].sector = one_in(6) ? sectors - below(4) : mostly(below((uint32_t)sectors));
                range[i].count = (uint32_t)mostly(below(64));
                range[i].flags = one_in(4) ? 1 : 0;
            }
            v_put(s, &n, range, 16 * k, 0);
        } else if (h.type == 8) v_put(s, &n, NULL, 20, 1);
        else if (h.type != 4 && h.type != 0x10000) v_pieces(s, &n, one_in(8) ? below(70000) : 512 * (1 + below(one_in(4) ? 256 : 8)), h.type != 1);
        v_put(s, &n, NULL, 1, 1);
        break;
    }
    case V_NET:
        if (q == 0) {
            v_pieces(s, &n, 1526 + below(600), 1);
            break;
        }
        v_put(s, &n, NULL, 12, 0);
        v_pieces(s, &n, one_in(6) ? below(70000) + 1 : 14 + below(1500), 0);
        break;
    case V_BALLOON: {
        static uint32_t pfn[1024];
        uint32_t k = one_in(8) ? 1024 : 4 + below(60), first = (uint32_t)((FREE_AT + 0x4000ull * below(768)) >> 12);
        for (uint32_t i = 0; i < k; i++) pfn[i] = one_in(64) ? (uint32_t)odd() : first + i;
        v_put(s, &n, pfn, 4 * k, 0);
        break;
    }
    case V_KEYBOARD: case V_MOUSE:
        if (q == 0) v_put(s, &n, NULL, 8, 1);
        else {
            uint16_t event[4] = {(uint16_t)PICK(0, 0x11, 0x14, 4), (uint16_t)below(4), (uint16_t)below(2), 0};
            v_put(s, &n, event, 8, 0);
        }
        break;
    case V_SND:
        if (q == 0) {
            uint32_t w[8] = {0};
            /* mostly in the order that starts a stream */
            w[0] = one_in(4) ? (uint32_t)PICK(1, 2, 0x100, 0x101, 0x102, 0x103, 0x104, 0x105, 0x200)
                             : (uint32_t[]){0x100, 0x101, 0x102, 0x104, 0x105, 0x103}[snd_step++ % 6];
            if (w[0] == 0x101) {
                w[2] = 0x4000, w[3] = 0x1000;
                uint8_t format[4] = {(uint8_t)(1 + below(2)), (uint8_t)PICK(5, 17, 19), (uint8_t)(6 + below(2)), 0};
                memcpy(&w[5], format, 4);
            } else if (w[0] < 0x101 || w[0] == 0x200) w[2] = 1 + below(3), w[3] = (uint32_t)PICK(8, 24, 32, 36);
            if (one_in(6)) w[1 + below(6)] = (uint32_t)odd();
            v_put(s, &n, w, 32, 0);
            v_put(s, &n, NULL, 4 + below(256), 1);
        } else if (q == 1) v_put(s, &n, NULL, 8, 1);
        else {
            uint32_t stream = (uint32_t)mostly(q == 2 ? 0 : 1);
            v_put(s, &n, &stream, 4, 0);
            v_pieces(s, &n, one_in(8) ? below(200000) + 1 : 1 + below(8192), q == 3);
            v_put(s, &n, NULL, 8, 1);
        }
        break;
    default:
        if (q == 0) v_pieces(s, &n, 64 + below(4096), 1);
        else {
            uint8_t reply[2] = {(uint8_t)(one_in(8) ? r64() : 1 + below(5)), (uint8_t)(below(4) | below(2) << 7)};
            v_put(s, &n, reply, 2, 0);
            if (one_in(2)) v_pieces(s, &n, 1 + below(4096), 0);
        }
        break;
    }
    return n;
}

static void put_desc(uint64_t table, uint32_t i, uint64_t at, uint32_t len, uint16_t flags, uint16_t next) {
    struct { uint64_t at; uint32_t len; uint16_t flags, next; } d = {at, len, flags, next};
    put(table + 16ull * i, &d, 16);
}

static void op_virtio(void) {
    int d = (int)below(V_DEVICES);
    uint64_t bar = vdev[d].bar;
    if (!bar) return;
    if (one_in(12) || rd(bar + 0x14, 1) != 15) virtio_setup(d);
    int qi = (int)below(vids[d].queues);
    Queue *q = &vdev[d].q[qi];
    for (int n = 1 + (int)below(4); n > 0; n--) {
        Seg s[16];
        uint32_t k = virtio_request(d, qi, s), head = below(q->size), slot = head;
        uint64_t table = q->desc;
        int indirect = one_in(6);
        if (indirect) {
            table = VQ_AT + (uint64_t)(d * 4 + qi) * 0x10000 + 0xc000, slot = 0;
            put_desc(q->desc, head, buffer_at(table, 16ull * k), length_of(16 * k), 4 | (one_in(8) ? 1 : 0), (uint16_t)below(q->size));
        }
        for (uint32_t i = 0; i < k; i++) {
            uint32_t next = one_in(64) ? (uint32_t)r64() & 0xffff : indirect ? i + 1 : (slot + 1) % q->size;
            uint16_t flags = (uint16_t)((i + 1 < k || one_in(64) ? 1 : 0) | (s[i].write ^ one_in(64) ? 2 : 0) | (one_in(96) ? 4 : 0));
            put_desc(table, slot, s[i].at, s[i].len, flags, (uint16_t)next);
            slot = indirect ? i + 1 : (slot + 1) % q->size;
        }
        put16(q->avail + 4 + 2ull * (q->idx % q->size), (uint16_t)mostly(head));
        q->idx = (uint16_t)(q->idx + (one_in(64) ? below(40) : 1));
        put16(q->avail + 2, q->idx);
    }
    wr(bar + 0x3000 + 4u * (unsigned)qi, (uint64_t)qi, 2);
    if (one_in(16)) rd(bar + 0x1000, 1);
    if (one_in(16)) wr(bar + 0x2000 + below(0x20), odd(), 1u << below(3)), rd(bar + 0x2000 + below(0x100), 1u << below(4));
    if (!race) hv_virtio_blk_drain(board.root_blk), hv_virtio_blk_drain(board.aux_blk);
}

/* ---- xHCI ---- */

#define X_BAR 0x58000000ull
#define X_CMD (XHCI_AT + 0x1000)
#define X_ERST (XHCI_AT + 0x2000)
#define X_EVENTS (XHCI_AT + 0x4000)               /* 0x1000 for each interrupter */
#define X_IN (XHCI_AT + 0x8000)                   /* an input context */
#define X_OUT(slot) (XHCI_AT + 0xa000 + (slot) * 0x400ull)
#define X_RING(slot, ep) (XHCI_AT + 0x10000 + (slot) * 0x8000ull + (ep) * 0x400ull)
#define X_DATA (XHCI_AT + 0x80000)
#define X_TRBS 64 /* a ring's, the last one its link */

static uint64_t xcfg;
typedef struct { uint32_t at, cycle; } XRing;
static XRing xcmd, xep[9][32];

static void x_push(XRing *r, uint64_t ring, uint64_t param, uint32_t status, uint32_t control) {
    struct { uint64_t param; uint32_t status, control; } t = {param, status, (control & ~1u) | r->cycle};
    put(ring + 16ull * r->at, &t, 16);
    if (++r->at < X_TRBS - 1) return;
    t.param = mostly(ring), t.status = 0, t.control = 6u << 10 | 2 | r->cycle;
    put(ring + 16ull * r->at, &t, 16);
    r->at = 0, r->cycle ^= 1;
}

static void xhci_setup(void) {
    pci_place(xcfg, 0, X_BAR);
    wr(X_BAR + 0x40, 2, 4); /* HCRST */
    memset(ram(XHCI_AT), 0, 0x80000);
    for (uint64_t s = 1; s <= 8; s++) put64(XHCI_AT + 8 * s, mostly(X_OUT(s)));
    for (uint64_t i = 0; i < 4; i++) {
        uint64_t reg = X_BAR + 0x1020 + 32 * i;
        uint32_t size = one_in(8) ? 1 + below(4) : 32;
        put64(X_ERST + 0x100 * i, mostly(X_EVENTS + 0x1000 * i)), put64(X_ERST + 0x100 * i + 8, mostly(size));
        put64(X_ERST + 0x100 * i + 16, X_EVENTS + 0x1000 * i + 0x800), put64(X_ERST + 0x100 * i + 24, size);
        wr(reg + 8, mostly(1 + below(2)), 4);
        wr(reg + 0x18, X_EVENTS + 0x1000 * i, 8);
        wr(reg + 0x10, mostly(X_ERST + 0x100 * i), 8);
        wr(reg, 2, 4);
    }
    xcmd = (XRing){0, 1};
    wr(X_BAR + 0x40 + 0x30, mostly(XHCI_AT), 8);
    wr(X_BAR + 0x40 + 0x18, mostly(X_CMD | 1), 8);
    wr(X_BAR + 0x40 + 0x38, 8, 4);
    wr(X_BAR + 0x40, 5, 4);
}

/* An empty ring for the endpoint, and its context at `at`. */
static void x_endpoint(uint64_t at, uint32_t slot, uint32_t ep) {
    memset(ram(X_RING(slot, ep)), 0, 0x400);
    xep[slot][ep] = (XRing){0, 1};
    put64(at, (uint64_t)(8u << 16 | 7u << 3) << 32);
    put64(at + 8, mostly(X_RING(slot, ep) | 1));
}

static void x_command(uint32_t type, uint32_t slot, uint32_t ep, uint64_t param, uint32_t more) {
    x_push(&xcmd, X_CMD, mostly(param), 0, type << 10 | (uint32_t)mostly(slot) << 24 | ep << 16 | more);
}

static void x_address(uint32_t slot, uint32_t port) {
    put64(X_IN, 3ull << 32);
    put64(X_IN + 32, (uint64_t)((uint32_t)mostly(port) << 16) << 32 | 1u << 27);
    x_endpoint(X_IN + 64, slot, 1);
    x_command(11, slot, 0, X_IN, one_in(8) ? 1u << 9 : 0);
}

static void x_configure(uint32_t slot, uint32_t ep) {
    put64(X_IN, (uint64_t)(uint32_t)mostly(1u << ep | below(2)) << 32 | (one_in(8) ? (uint32_t)r64() : 0));
    x_endpoint(X_IN + 32 * (ep + 1), slot, ep);
    x_command(12, slot, 0, X_IN, one_in(12) ? 1u << 9 : 0);
}

/* A request to a device's endpoint 0, as the HID drivers make them. */
static void x_control(uint32_t slot) {
    static const struct { uint8_t type, request; uint16_t value; } known[] = {
        {0x80, 6, 0x0100}, {0x80, 6, 0x0200}, {0x80, 6, 0x0300}, {0x80, 6, 0x0301}, {0x80, 6, 0x0302}, {0x80, 6, 0x0303},
        {0x81, 6, 0x2200}, {0x81, 6, 0x2100}, {0x80, 0, 0},      {0x81, 0, 0},      {0x82, 0, 0},      {0x80, 8, 0},
        {0xa1, 1, 0x0301}, {0xa1, 1, 0x0300}, {0xa1, 1, 0x0302}, {0xa1, 1, 0x03d1}, {0xa1, 1, 0x03d3}, {0xa1, 1, 0x03d0},
        {0xa1, 1, 0x03a1}, {0xa1, 1, 0x037f}, {0xa1, 1, 0x03c8}, {0xa1, 1, 0x03d9}, {0xa1, 1, 0x03db}, {0xa1, 1, 0x0102},
        {0xa1, 1, 0x013f}, {0xa1, 1, 0x0144}, {0xa1, 2, 0},      {0xa1, 3, 0},      {0x21, 10, 0},     {0x21, 9, 0x0301},
        {0x21, 9, 0x0302}, {0x21, 9, 0x0301}, {0x00, 9, 1},      {0x01, 11, 0},     {0x02, 1, 0},      {0xc0, 1, 0},
    };
    uint32_t k = below(COUNT(known)), length = (uint32_t)PICK(0, 1, 2, 4, 8, 18, 34, 64, 255, 256, 257, 1387, 0xffff);
    uint8_t setup[8] = {known[k].type, known[k].request, (uint8_t)known[k].value, (uint8_t)(known[k].value >> 8), 0, 0,
                        (uint8_t)length, (uint8_t)(length >> 8)};
    if (one_in(16)) setup[below(8)] = (uint8_t)r64();
    uint64_t packet, data = X_DATA + below(0x10000);
    memcpy(&packet, setup, 8);
    uint32_t in = setup[0] >> 7, ioc = 1u << 5;
    if (!in) put16(data, (uint16_t)(one_in(3) ? 0x0102 : 1 | PICK(0xd1, 0xd3, 0xd0, 0xa1, 0x7f, 0xc8, 0xd9, 0xdb) << 8));
    XRing *r = &xep[slot][1];
    uint64_t ring = X_RING(slot, 1);
    x_push(r, ring, packet, 8, 2u << 10 | 1u << 6 | (one_in(2) ? ioc : 0));
    if (length && !one_in(16)) x_push(r, ring, buffer_at(data, length), length_of(length) & 0x1ffff, 3u << 10 | in << 16 | 4 | ioc);
    x_push(r, ring, 0, one_in(8) ? (uint32_t)r64() & 0xffc00000 : 0, 4u << 10 | ioc);
    wr(X_BAR + 0x2000 + 4 * slot, mostly(1), 4);
}

static void op_xhci(void) {
    if (!xcfg) return;
    if (one_in(60) || !(rd(X_BAR + 0x40, 4) & 1)) {
        xhci_setup();
        for (uint32_t s = 1; s <= 3; s++) {
            x_command(9, 0, 0, 0, 0);
            x_address(s, s);
            wr(X_BAR + 0x2000, 0, 4);
            x_configure(s, 3);
            wr(X_BAR + 0x2000, 0, 4);
        }
    }
    uint32_t slot = 1 + below(one_in(4) ? 8 : 3), ep = one_in(6) ? below(32) : 3;
    switch (below(10)) {
    case 0: x_address(slot, 1 + below(3)), wr(X_BAR + 0x2000, 0, 4); break;
    case 1: x_configure(slot, one_in(4) ? 1 + below(30) : 3), wr(X_BAR + 0x2000, 0, 4); break;
    case 2: {
        uint32_t type = one_in(12) ? below(64) : (uint32_t)PICK(9, 10, 13, 14, 15, 15, 16, 16, 17, 23);
        uint64_t param = type == 16 ? X_RING(slot, ep) | 1 : X_IN;
        if (type == 16) xep[slot][ep] = (XRing){0, 1};
        x_command(type, slot, ep, param, 0);
        wr(X_BAR + 0x2000, 0, 4);
        break;
    }
    case 3: case 4: case 5: x_control(slot); break;
    case 6: case 7: case 8:
        for (uint32_t n = 1 + below(8); n; n--) {
            uint32_t length = one_in(4) ? below(80) : 64;
            uint32_t type = one_in(24) ? below(16) : 1;
            x_push(&xep[slot][ep], X_RING(slot, ep), buffer_at(X_DATA + below(0x10000), length),
                   (length_of(length) & 0x1ffff) | (one_in(8) ? (uint32_t)r64() & 0xffc00000 : 0), type << 10 | 1u << 5 | 4);
        }
        wr(X_BAR + 0x2000 + 4 * slot, mostly(ep), 4);
        break;
    default:
        wr(X_BAR + 0x440 + 16 * below(3), one_in(2) ? 1u << (4 + below(20)) : r64(), 4);
        rd(X_BAR + below(0x2100), 1u << below(4));
        break;
    }
}

/* ---- graphics ---- */

#define PG(n) ((uint32_t)(PVG_AT >> 14) + (uint32_t)(n)) /* page numbers in the graphics driver's memory */
#define PA(page) ((uint64_t)(page) << 14)
#define PG_FIFO PG(0)          /* 4 pages: stamps, then the root ring */
#define PG_ROOT PG(4)
#define PG_CTABLE(ch) PG(4 + (ch))
#define PG_CRING(ch) PG(8 + 2 * (ch))
#define PG_DISPLAY PG(20)
#define PG_INFO PG(21)
#define PG_DESCS PG(22)        /* 2 pages of surface descriptions */
#define PG_MAPPER PG(24)       /* the mapper's ring, and its table at + 0x2000 */
#define PG_LISTS PG(25)        /* 8 pages: surfaces' page lists */
#define PG_TROOT(t) PG(40 + 4 * (t)) /* a task's root page and up to three levels of table */
#define PG_DATA(t) PG(64 + 256 * (t))
#define TASKS 4
#define TASK_PAGES 256
#define CHANNELS 5
#define CRING_SIZE 0x8000u
#define ROOT_RING 0xc000u
#define MAPPINGS 32

/* A task's own addresses */
#define T_OBJECTS 0x4000ull
#define T_RECORDS 0x8000ull  /* 0x200 for each object */
#define T_COMMANDS 0x10000ull
#define T_LIBRARIES 0x20000ull /* a page for each function */
#define T_PIPELINES 0x34000ull /* 0x200 for each of 10 records */
#define T_DATA_PAGE 14u
#define REFS 64
#define F_REF 1u /* the first of the objects that are the pipelines' functions */

enum Kind { K_NONE, K_BUFFER, K_TEXTURE, K_LINEAR, K_PLAIN, K_HEAP, K_HEAP_BUFFER, K_HEAP_TEXTURE, K_MAPPED, K_VIEW, K_SAMPLER,
            K_DEPTH, K_FENCE, K_FUNCTION, K_PIPELINE, K_KERNEL, K_PATCHES, K_TILE, KINDS };
static uint8_t kinds[TASKS][REFS];
static uint16_t formats[TASKS][REFS]; /* a texture's, for views of it */
static uint32_t root_wp, stamp, stamped[CHANNELS + 1]; /* the last stamp, and each channel's last */
static int old_driver;
static FuzzPipelines pipelines;

typedef struct { uint8_t b[12288]; uint32_t n; } Bytes;
static void b_put(Bytes *o, const void *p, uint32_t n) {
    if (o->n + n <= sizeof o->b) memcpy(o->b + o->n, p, n), o->n += n;
}
static void b16(Bytes *o, uint64_t v) { uint16_t x = (uint16_t)v; b_put(o, &x, 2); }
static void b32(Bytes *o, uint64_t v) { uint32_t x = (uint32_t)v; b_put(o, &x, 4); }
static void b64(Bytes *o, uint64_t v) { b_put(o, &v, 8); }

static uint64_t task_pa(uint32_t task, uint64_t at) { return PA(PG_DATA(task)) + at; }

static uint32_t pick_ref(uint32_t task, enum Kind a, enum Kind b) {
    if (one_in(96)) return one_in(2) ? below(REFS) : (uint32_t)odd();
    for (uint32_t i = 0, at = below(REFS); i < REFS; i++) {
        uint32_t ref = (at + i) % REFS;
        if (ref && (kinds[task][ref] == a || kinds[task][ref] == b)) return ref;
    }
    return 0;
}

static void ring_put(uint64_t pa, uint32_t size, uint32_t at, const uint8_t *from, uint32_t n) {
    for (uint32_t i = 0; i < n; i += 4) put(pa + (at + i) % size, from + i, n - i < 4 ? n - i : 4);
}

static void root_command(uint32_t op, const uint32_t *args, uint32_t n) {
    uint32_t cmd[16] = {op, 12 + 4 * n, ++stamp};
    memcpy(cmd + 3, args, 4ull * n);
    cmd[1] = (uint32_t)mostly(cmd[1]);
    ring_put(PA(PG_FIFO) + 0x4000, ROOT_RING, root_wp % ROOT_RING, (uint8_t *)cmd, 12 + 4 * n);
    root_wp += 12 + 4 * n;
    wr(VMAPPLE_GFX + 0x1008, mostly(root_wp), 4);
    uint32_t seen = (uint32_t)rd(VMAPPLE_GFX + 0x100c, 4);
    if (seen != root_wp) root_wp = seen & ~3u;
}

/* A command on a channel, its bytes in the ring's two pages, and the doorbell. */
static void channel_command(uint32_t ch, uint32_t op, const void *args, uint32_t n) {
    uint64_t rec = PA(PG_ROOT) + 0x400 + 0x14 * (ch - 1);
    static Bytes o;
    uint32_t barriers = one_in(8) ? 1 + below(3) : 0;
    o.n = 0;
    b32(&o, op | (one_in(200) ? (uint32_t)r64() << 16 : barriers << 16));
    b32(&o, mostly(12 + 8 * barriers + n));
    b32(&o, ++stamp);
    for (uint32_t i = 0; i < barriers; i++) { /* for work that is there: a channel waits thousands of polls for any other */
        uint32_t other = 1 + below(CHANNELS);
        b32(&o, other), b32(&o, one_in(2000) ? stamp + 1 : stamped[other]);
    }
    stamped[ch] = stamp;
    b_put(&o, args, n);
    uint32_t len = o.n + 3 & ~3u, at = get32(rec) & ~3u;
    if (get32(rec + 4) != at && one_in(4)) put32(rec + 4, at); /* a channel that waits for what never comes: past it */
    ring_put(PA(PG_CRING(ch)), CRING_SIZE, at % CRING_SIZE, o.b, len);
    if (get32(rec + 4) % 4) put32(rec + 4, at);
    put32(rec, one_in(200) ? (uint32_t)odd() : at + len);
    wr(VMAPPLE_GFX + 0x1020, mostly(ch), 4);
    if (!race) hv_pvg_lite_quiesce(board.pvg);
}

/* Pipelines go to Metal as they were made, its serialized format being its own. So they are written here once, out of the
   second thread's sight, and only their claimed lengths are ever wrong. */
static void pipelines_put(uint32_t t) {
    if (!pipelines.descriptor_len[0]) return;
    for (uint32_t i = 0; i < FUZZ_FUNCTIONS; i++)
        memcpy(ram(task_pa(t, T_LIBRARIES + i * 0x4000ull)), pipelines.library[i], pipelines.library_len[i]);
    static const uint32_t tags[4] = {0xe, 0xb, 0xe, 0x33};
    for (uint32_t i = 0; i < 10; i++) {
        uint32_t n = pipelines.descriptor_len[i % 4];
        uint32_t head[4] = {tags[i % 4], 16 + n, 0, i == 8 ? n + 1 : i == 9 ? ~0u : n};
        uint8_t *to = ram(task_pa(t, T_PIPELINES + 0x200ull * i));
        memcpy(to, head, 16), memcpy(to + 16, pipelines.descriptor[i % 4], n);
    }
}

/* A process's page tables and object list. Nothing it does is read while those are wrong, so op_pvg soon puts them right. */
static uint8_t broken[TASKS];
static void task_define(uint32_t t) {
#define PLACE(v) (broken[t] ? mostly(one_in(3) ? odd() : (v)) : (uint64_t)(v))
    broken[t] = !broken[t] && one_in(6);
    uint32_t depth = 1 + below(3);
    for (uint32_t level = 0; level + 1 < depth; level++) put32(PA(PG_TROOT(t) + 1 + level), PG_TROOT(t) + 2 + level);
    for (uint32_t i = 0; i < TASK_PAGES; i++) put32(PA(PG_TROOT(t) + depth) + 4 * i, PG_DATA(t) + i);
    put32(PA(PG_TROOT(t)), (uint32_t)PLACE(PG_TROOT(t) + 1));
    put32(PA(PG_TROOT(t)) + 4, (uint32_t)PLACE(depth));
    uint32_t id = broken[t] && one_in(4) ? TASKS + (uint32_t)(odd() & 0xffffff) : t; /* not another's, which would not know */
    uint32_t a[4] = {id << 1, 0, 0, (uint32_t)PLACE(PG_TROOT(t))};
    if (one_in(2)) root_command(0x38, a, 4);
    else channel_command(1, 0x38, a, 16);
    if (old_driver) return;
    Bytes o = {.n = 0};
    b32(&o, id), b64(&o, PLACE(T_OBJECTS)), b64(&o, 0x7000), b32(&o, REFS * 12), b32(&o, REFS * 24);
    channel_command(1, 0x44, o.b, o.n);
#undef PLACE
}

static void pvg_registers(void) {
    wr(VMAPPLE_GFX + 0x1030, mostly(PG_FIFO), 4);
    wr(VMAPPLE_GFX + 0x1010, mostly(0x4000), 4);
    wr(VMAPPLE_GFX + 0x1004, mostly(0x4000 + ROOT_RING), 4);
    wr(VMAPPLE_GFX + 0x101c, mostly(PG_ROOT), 4);
    wr(VMAPPLE_GFX + 0x1000, 1, 4);
    wr(VMAPPLE_IOSFC + 0x1000, mostly(PA(PG_MAPPER)), 8);
    wr(VMAPPLE_IOSFC + 0x1008, mostly(64), 8);
    wr(VMAPPLE_IOSFC + 0x1010, mostly(PA(PG_MAPPER) + 0x2000), 8);
}

static void pvg_setup(void) {
    old_driver = one_in(4);
    memset(kinds, 0, sizeof kinds);
    root_wp = stamp = 0;
    memset(stamped, 0, sizeof stamped);
    for (uint32_t ch = 1; ch <= CHANNELS; ch++) {
        uint32_t rec[5] = {0, 0, ~0u, ch, PG_CTABLE(ch)};
        put(PA(PG_ROOT) + 0x400 + 0x14 * (ch - 1), rec, sizeof rec);
        put32(PA(PG_CTABLE(ch)), PG_CRING(ch)), put32(PA(PG_CTABLE(ch)) + 4, PG_CRING(ch) + 1);
    }
    for (uint32_t i = 0; i < 2; i++) put32(PA(PG_MAPPER) + 0x2000 + 4 * i, (uint32_t)(PA(PG_DESCS + i) >> 12) | 1);
    pvg_registers();
    for (uint32_t t = 0; t < TASKS; t++) pipelines_put(t), task_define(t);
    uint32_t info[3] = {64, 0, PG_INFO};
    root_command(0x3a, info, 3);
    uint32_t page[2] = {0, PG_DISPLAY};
    channel_command(4, 1, page, 8);
}

typedef struct { uint32_t type, format, w, h, d, mips, samples, layers, usage, options; } Image;
static uint32_t pixel_size(uint32_t format) {
    return format == 10 ? 1 : format == 30 ? 2 : format == 115 ? 8 : 4;
}
static Image image(void) {
    Image i = {2, (uint32_t)PICK(80, 80, 80, 70, 81, 10, 30, 115), 1 + below(256), 1 + below(256), 1, 1, 1, 1, 5, 0};
    if (one_in(64)) i.format = below(700);
    if (one_in(64)) i.w = (uint32_t)odd();
    if (one_in(64)) i.h = (uint32_t)odd();
    if (one_in(16)) i.usage = below(32);
    if (one_in(32)) i.options = below(0x400);
    return i;
}

static void image_v1(Bytes *o, const Image *i) {
    uint8_t head[2] = {(uint8_t)(i->type | (one_in(16) ? below(16) << 4 : 0)), (uint8_t)i->usage};
    b_put(o, head, 2), b16(o, i->format), b32(o, i->w), b32(o, i->h), b32(o, i->d);
    b16(o, i->mips), b16(o, i->samples), b16(o, i->layers), b16(o, i->options);
}
static void image_v2(Bytes *o, const Image *i) {
    uint8_t d[0x38] = {(uint8_t)i->type, (uint8_t)i->format, (uint8_t)(i->format >> 8)};
    memcpy(d + 3, &i->usage, 4), memcpy(d + 7, &i->w, 4), memcpy(d + 11, &i->h, 4), memcpy(d + 15, &i->d, 4);
    memcpy(d + 19, &i->mips, 2), memcpy(d + 21, &i->samples, 2), memcpy(d + 23, &i->layers, 2), memcpy(d + 25, &i->options, 2);
    for (int k = 0; k < 4; k++) d[0x23 + k] = one_in(16) ? (uint8_t)below(8) : (uint8_t)(2 + k);
    b_put(o, d, sizeof d);
}
static void image_put(Bytes *o, const Image *i, int v2) { v2 ? image_v2(o, i) : image_v1(o, i); }

static uint32_t data_page(uint32_t pages) { return T_DATA_PAGE + below(TASK_PAGES - T_DATA_PAGE - pages); }

static uint32_t metallib_make(uint8_t *out, uint32_t cap, int vary);

static void make_object(uint32_t task, uint32_t ref, enum Kind kind) {
    static Bytes o;
    o.n = 0;
    uint32_t type = 8;
    if (ref - F_REF < FUZZ_FUNCTIONS && !one_in(8)) kind = K_FUNCTION;
    Image i = image();
    int v2 = one_in(2);
    switch (kind) {
    case K_BUFFER: {
        uint32_t pages = 1 + below(8);
        type = one_in(8) ? 19 : 1;
        b64(&o, mostly(pages << 14)), b32(&o, mostly(data_page(pages))), b32(&o, 0);
        break;
    }
    case K_TEXTURE: {
        uint32_t row = (i.w % 4096) * pixel_size(i.format), size;
        type = one_in(8) ? 3 : 2;
        i.mips = one_in(4) && i.w > 8 && i.h > 8 ? 1 + below(3) : 1;
        size = row * (i.h % 4096) * 2;
        b64(&o, mostly((size + 0x3fff) & ~0x3fffull)), b32(&o, mostly(data_page(40)));
        b16(&o, mostly(i.mips)), b16(&o, mostly(1));
        b64(&o, mostly(0)), b64(&o, mostly(size)); /* then the block height, in a word at + 0x14 */
        b32(&o, 1u << 8);
        for (uint32_t k = 0, at = 0; k < i.mips; k++) {
            uint32_t w = i.w >> k ? i.w >> k : 1, h = i.h >> k ? i.h >> k : 1;
            b64(&o, mostly(at)), b64(&o, 0), b64(&o, mostly((w % 4096) * pixel_size(i.format)));
            b32(&o, mostly(w)), b32(&o, mostly(h)), b32(&o, mostly(1));
            at += (w % 4096) * pixel_size(i.format) * (h % 4096);
        }
        b32(&o, v2 ? 0x34 : 1), b32(&o, v2 ? 0x38 : 24), b32(&o, ref);
        image_put(&o, &i, v2);
        break;
    }
    case K_LINEAR:
        b32(&o, v2 ? 0x37 : 9), b32(&o, 64), b32(&o, ref), b32(&o, pick_ref(task, K_BUFFER, K_BUFFER));
        i.w = 1 + below(64), i.h = 1 + below(64), i.usage &= 1;
        b64(&o, mostly(256 * below(4))), b64(&o, mostly((i.w * pixel_size(i.format) + 255) & ~255u));
        image_put(&o, &i, v2);
        break;
    case K_PLAIN:
        b32(&o, v2 ? 0x34 : one_in(2) ? 1 : 0x14), b32(&o, 56), b32(&o, ref);
        i.options = 0x20;
        image_put(&o, &i, v2);
        break;
    case K_HEAP: {
        uint32_t pages = 16 + below(64);
        uint8_t flags = (uint8_t)below(4);
        type = 13;
        b32(&o, mostly(data_page(pages))), b64(&o, mostly(pages << 14)), b_put(&o, &flags, 1);
        break;
    }
    case K_HEAP_BUFFER:
        type = 14;
        b32(&o, pick_ref(task, K_HEAP, K_HEAP)), b64(&o, mostly(below(8) << 14)), b64(&o, mostly((1 + below(8)) << 14));
        break;
    case K_HEAP_TEXTURE:
        b32(&o, v2 ? 0x38 : 0x15), b32(&o, 64), b32(&o, ref), b32(&o, pick_ref(task, K_HEAP, K_HEAP));
        i.w = 1 + below(64), i.h = 1 + below(64);
        image_put(&o, &i, v2);
        if (v2) o.n -= 0x38 - 0x2c;
        else b32(&o, 0), b64(&o, 0);
        b64(&o, mostly(below(4) << 16));
        break;
    case K_MAPPED:
        type = 0xb;
        i.format = (uint32_t)PICK(80, 80, 80, 115, 10, 30, 542);
        if (one_in(2)) i.w = 64, i.h = 64;
        b64(&o, mostly(below(MAPPINGS))), b32(&o, v2 ? 0x39 : 1), b32(&o, v2 ? 0x38 : 40), b32(&o, ref);
        image_put(&o, &i, v2);
        if (v2) o.n -= 0x38 - 0x28;
        else b64(&o, 0);
        b32(&o, mostly(below(3)));
        b32(&o, 0), b64(&o, 0);
        break;
    case K_VIEW: {
        uint32_t of = one_in(3) ? pick_ref(task, K_MAPPED, K_VIEW) : pick_ref(task, K_TEXTURE, K_PLAIN);
        if (of < REFS && !one_in(32)) i.format = formats[task][of];
        b32(&o, PICK(7, 8, 0x1b)), b32(&o, 64), b32(&o, ref), b32(&o, of);
        b16(&o, i.format), b16(&o, mostly(2)), b64(&o, mostly(0)), b64(&o, mostly(1)), b64(&o, mostly(0)), b64(&o, mostly(1));
        b32(&o, 0x05040302);
        break;
    }
    case K_SAMPLER:
        type = 7;
        b32(&o, 3), b32(&o, 32), b32(&o, ref);
        b64(&o, one_in(32) ? r64() : 0x180000000ull | below(2) | below(2) << 2 | below(5) << 8 | below(5) << 12 | below(3) << 24 | (1 + below(16)) << 26), b32(&o, 0), b32(&o, 0x42000000);
        break;
    case K_DEPTH:
        type = 7;
        b32(&o, 4), b32(&o, 40), b32(&o, ref), b32(&o, below(64));
        for (int k = 0; k < 2; k++) b32(&o, below(1u << 12)), b32(&o, r64()), b32(&o, r64());
        break;
    case K_FENCE:
        type = 7;
        b32(&o, 0xd), b32(&o, 12), b32(&o, ref);
        break;
    case K_PIPELINE: {
        uint32_t i = below(one_in(8) ? 10 : 8), n = 16 + pipelines.descriptor_len[i % 4];
        if (n == 16) return;
        uint32_t entry[3] = {7 | n << 8, (uint32_t)T_PIPELINES + 0x200 * i, 0};
        put(task_pa(task, T_OBJECTS + 12ull * ref), entry, 12);
        kinds[task][ref] = (uint8_t)(K_PIPELINE + i % 4);
        return;
    }
    default: {
        static uint8_t lib[8192];
        uint32_t n, page = data_page(1);
        type = 6;
        if (ref - F_REF < FUZZ_FUNCTIONS && pipelines.descriptor_len[0]) {
            n = pipelines.library_len[ref - F_REF], page = (uint32_t)(T_LIBRARIES >> 14) + ref - F_REF;
        } else {
            uint32_t of = below(FUZZ_FUNCTIONS), size = pipelines.library_len[of];
            if (one_in(2) && size && size <= sizeof lib) { /* a real one, with a few bytes of its lists changed */
                memcpy(lib, pipelines.library[of], n = size);
                for (uint32_t k = 1 + below(3); k; k--) lib[below(one_in(4) ? n : 420) % n] = (uint8_t)(one_in(2) ? r64() : odd());
            } else n = metallib_make(lib, sizeof lib, one_in(2));
            put(task_pa(task, (uint64_t)page << 14), lib, n);
        }
        b64(&o, mostly((uint64_t)page << 14)), b32(&o, mostly(n)), b32(&o, mostly(0xf)), b32(&o, 20);
        break;
    }
    }
    /* A new place in the slot most times: the entry then differs, and the object is made again. */
    uint64_t at = T_RECORDS + 0x200ull * ref + 4 * below(16);
    if (o.n > 0x1c0) o.n = 0x1c0;
    put(task_pa(task, at), o.b, o.n);
    uint64_t list = task_pa(task, T_OBJECTS + 12ull * ref);
    put32(list, (uint32_t)mostly(type) | (uint32_t)(one_in(40) ? below(o.n + 8) : o.n) << 8);
    put64(list + 4, mostly(at));
    kinds[task][ref] = (uint8_t)kind, formats[task][ref] = (uint16_t)i.format;
}

/* One call of an encoder: a tag, its size, its fields. */
static uint32_t call_begin(Bytes *o, uint32_t tag) {
    b32(o, tag), b32(o, 0);
    return o->n;
}
static void call_end(Bytes *o, uint32_t from) {
    if (one_in(64) && o->n > from) o->n = from + (below(o->n - from) & ~3u); /* cut short */
    uint32_t size = (uint32_t)mostly(o->n - from + 8);
    memcpy(o->b + from - 4, &size, 4);
}

static void attachment(Bytes *o, uint32_t task, uint32_t ref) {
    b32(o, ref), b32(o, one_in(32) ? pick_ref(task, K_TEXTURE, K_PLAIN) : 0);
    b16(o, mostly(0)), b16(o, mostly(0)), b16(o, mostly(0)), b16(o, 0), b16(o, 0), b16(o, 0);
    b16(o, mostly(below(3))), b16(o, mostly(below(2))), b32(o, 0);
}

static void render_pass(Bytes *o, uint32_t task) {
    if (one_in(8)) {
        uint32_t c = call_begin(o, 30 + below(7));
        b32(o, mostly(PICK(1, 1, 4, 16, 32 | 32 << 16))), call_end(o, c);
    }
    uint32_t c = call_begin(o, 26);
    attachment(o, task, 0), b64(o, 0), b32(o, 0);
    attachment(o, task, 0), b32(o, 0), b32(o, 0);
    for (uint32_t i = 0; i < 8; i++) {
        attachment(o, task, i == 0 || one_in(64) ? pick_ref(task, one_in(2) ? K_TEXTURE : K_PLAIN, K_MAPPED) : 0);
        for (int k = 0; k < 4; k++) b64(o, 0x3fe0000000000000ull);
    }
    b32(o, one_in(12) ? pick_ref(task, K_BUFFER, K_BUFFER) : 0);
    b64(o, mostly(0)), b64(o, mostly(0)), b64(o, mostly(0));
    call_end(o, c);
}

/* {index, count}, then count references, each followed by `extra` 64-bit offsets */
static void bind_list(Bytes *o, uint32_t task, uint32_t tag, enum Kind a, enum Kind b, uint32_t extra, uint32_t limit) {
    uint32_t c = call_begin(o, tag), n = 1 + below(one_in(8) ? limit : 4);
    b32(o, mostly(below(4))), b32(o, mostly(n));
    for (uint32_t i = 0; i < n; i++) {
        b32(o, pick_ref(task, a, b));
        for (uint32_t k = 0; k < extra; k++) b64(o, mostly(256 * below(16)));
    }
    call_end(o, c);
}

/* A draw, its counts small: the GPU is real, and other programs use it. */
static void draw_call(Bytes *o, uint32_t task) {
    uint32_t tag = below(22), primitive = below(5), n = below(7), of = 1 + below(2), wide = below(2), c;
    if (tag > 19) tag = tag == 20 ? 155 : 162;
    if (one_in(32)) tag = 20 + below(80);
    uint32_t points = one_in(16) ? below(40) : 3, list = one_in(2) ? pick_ref(task, K_BUFFER, K_HEAP_BUFFER) : 0;
    uint32_t buffer = tag > 5 ? pick_ref(task, K_BUFFER, K_HEAP_BUFFER) : 0;
    uint64_t at = one_in(3) ? 0x4000 - 2ull * below(12) : mostly(0);
    c = call_begin(o, tag);
    switch (tag) {
    case 0: b32(o, primitive), b64(o, 0), b64(o, n); break;
    case 1: b32(o, primitive), b16(o, 0), b16(o, n); break;
    case 2: b64(o, 0), b64(o, n), b64(o, of), b16(o, primitive), b16(o, 0); break;
    case 3: b16(o, 0), b16(o, n), b16(o, of), b16(o, primitive); break;
    case 4: b64(o, 0), b64(o, n), b64(o, of), b64(o, 1), b16(o, primitive), b16(o, 0); break;
    case 5: b16(o, 0), b16(o, n), b16(o, of), b16(o, 1), b16(o, primitive), b16(o, 0); break;
    case 6: case 8: b16(o, primitive), b16(o, wide), b32(o, buffer), b64(o, n), b64(o, at), b64(o, of); break;
    case 7: case 9: b16(o, primitive), b16(o, wide), b32(o, buffer), b16(o, n), b16(o, at), b16(o, of), b16(o, 0); break;
    case 10: b16(o, primitive), b16(o, wide), b32(o, buffer), b64(o, at), b64(o, n), b64(o, of), b64(o, 0), b64(o, 0); break;
    case 11: b16(o, primitive), b16(o, wide), b32(o, buffer), b16(o, at), b16(o, n), b16(o, of), b16(o, 0), b16(o, 0), b16(o, 0); break;
    case 12: b64(o, mostly(0)), b64(o, n), b32(o, list), b64(o, at), b64(o, of), b64(o, 0), b16(o, points); break;
    case 13: b16(o, mostly(0)), b16(o, n), b32(o, list), b16(o, at), b16(o, of), b16(o, 0), b16(o, points); break;
    case 14: b64(o, mostly(0)), b64(o, n), b32(o, list), b64(o, mostly(0)), b32(o, buffer), b64(o, at), b64(o, of), b64(o, 0), b16(o, points); break;
    case 15: b16(o, mostly(0)), b16(o, n), b32(o, list), b16(o, mostly(0)), b32(o, buffer), b16(o, at), b16(o, of), b16(o, 0), b16(o, points); break;
    case 155: case 162:
        b64(o, mostly(one_in(4) ? below(40) : 16)), b64(o, mostly(16)), b64(o, mostly(1));
        for (int i = 0; i < 6; i++) b64(o, mostly(i < 3 ? 0 : i < 5 ? 16 : 1));
        break;
    /* Indirect draws, 16 to 19, name no buffer: their counts would be any bytes, too much for a GPU that others use. */
    default:
        for (int i = 0; i < 16; i++) {
            uint32_t v = i < 4 && !(i & 1) ? below(3) : 0;
            b32(o, tag == 16 && !i ? 0 : v); /* 16 has its buffer first, and objects 1 and 2 can be one */
        }
        break;
    }
    call_end(o, c);
}

static void render_call(Bytes *o, uint32_t task) {
    uint32_t c;
    switch (below(36)) {
    case 0: case 1: bind_list(o, task, (uint32_t)PICK(125, 110, 157), K_BUFFER, K_HEAP_BUFFER, 1, 31); return;
    case 2: case 3: bind_list(o, task, (uint32_t)PICK(114, 161, 129), K_TEXTURE, one_in(2) ? K_VIEW : K_MAPPED, 0, 128); return;
    case 4: bind_list(o, task, (uint32_t)PICK(112, 127), K_SAMPLER, K_SAMPLER, 0, 16); return;
    case 5: bind_list(o, task, 165, K_BUFFER, K_HEAP_BUFFER, 2, 31); return;
    case 6: { /* samplers and their clamps */
        uint32_t n = 1 + below(16);
        c = call_begin(o, one_in(2) ? 113 : 128);
        b32(o, 0), b32(o, mostly(n));
        for (uint32_t i = 0; i < 3 * n; i++) b32(o, i < n ? pick_ref(task, K_SAMPLER, K_SAMPLER) : 0);
        break;
    }
    case 7: { /* resources in use */
        uint32_t n = 1 + below(one_in(8) ? 256 : 8);
        c = call_begin(o, one_in(2) ? 135 : 137);
        b32(o, mostly(n)), b16(o, 1 + below(3)), b16(o, o->b[o->n - 13] == 137 ? 1 + below(3) : 0);
        for (uint32_t i = 0; i < n; i++) b32(o, pick_ref(task, K_BUFFER, K_TEXTURE));
        break;
    }
    case 8: {
        int stages = one_in(2);
        uint32_t n = 1 + below(4);
        c = call_begin(o, stages ? 27 : 134);
        b32(o, mostly(n));
        if (stages) b32(o, 1 + below(3));
        for (uint32_t i = 0; i < n; i++) b32(o, pick_ref(task, K_HEAP, K_HEAP));
        break;
    }
    case 9: c = call_begin(o, 24 + below(2)), b32(o, pick_ref(task, K_FENCE, K_FENCE)), b32(o, 1 + below(3)); break;
    case 10: c = call_begin(o, 104), b32(o, pick_ref(task, K_DEPTH, K_DEPTH)); break;
    case 11: c = call_begin(o, 116), b32(o, pick_ref(task, (enum Kind)PICK(K_PIPELINE, K_PIPELINE, K_PATCHES, K_TILE), one_in(16) ? K_KERNEL : K_PIPELINE)); break;
    case 12: c = call_begin(o, one_in(2) ? 117 : 118), b64(o, mostly(0)), b64(o, mostly(0)), b64(o, mostly(1)), b64(o, mostly(1)); break;
    case 13:
        c = call_begin(o, one_in(2) ? 130 : 131);
        for (int i = 0; i < 6; i++) b64(o, i == 2 || i == 3 || i == 5 ? 0x3ff0000000000000ull : 0);
        break;
    case 14: c = call_begin(o, (uint32_t)PICK(107, 109, 115, 124)), b32(o, mostly(below(2))); break;
    case 15: c = call_begin(o, (uint32_t)PICK(101, 108, 119, 123)), b64(o, 0), b64(o, 0); break;
    case 16: c = call_begin(o, one_in(2) ? 126 : 111), b32(o, below(4)), b64(o, mostly(0)); break;
    case 17: c = call_begin(o, 164), b32(o, pick_ref(task, K_BUFFER, K_BUFFER)), b64(o, one_in(4) ? odd() : 0x4000 - 4 * below(4)); break;
    case 18: c = call_begin(o, 122), b32(o, pick_ref(task, K_BUFFER, K_BUFFER)), b64(o, mostly(0)), b64(o, mostly(0)); break;
    default: draw_call(o, task); return;
    }
    call_end(o, c);
}

static void compute_call(Bytes *o, uint32_t task) {
    uint32_t c;
    switch (below(10)) {
    case 0: case 1: bind_list(o, task, 203, K_BUFFER, K_HEAP_BUFFER, 1, 31); return;
    case 2: bind_list(o, task, 206, K_TEXTURE, K_MAPPED, 0, 128); return;
    case 3: bind_list(o, task, 204, K_SAMPLER, K_SAMPLER, 0, 16); return;
    case 4: c = call_begin(o, 212 + below(2)), b32(o, pick_ref(task, K_FENCE, K_FENCE)); break;
    case 5: c = call_begin(o, 208), b32(o, pick_ref(task, K_KERNEL, one_in(16) ? K_PIPELINE : K_KERNEL)); break;
    case 6: c = call_begin(o, 211), b64(o, mostly(16 * below(64))), b32(o, mostly(below(8))); break;
    case 7: c = call_begin(o, (uint32_t)PICK(214, 215, 216, 219)), b32(o, 32), b32(o, 32); break;
    case 8: c = call_begin(o, 207), b32(o, below(4)), b64(o, mostly(0)); break;
    default:
        c = call_begin(o, one_in(8) ? 200 + below(24) : (uint32_t)PICK(200, 202, 209));
        for (int i = 0; i < 6; i++) b64(o, 1 + below(4));
        break;
    }
    call_end(o, c);
}

static void blit_call(Bytes *o, uint32_t task) {
    uint32_t c, tag = (uint32_t)PICK(300, 301, 301, 302, 303, 306, 306, 307, 316, 317, 308), w = 1 + below(8), h = 1 + below(8);
    uint32_t tex = pick_ref(task, one_in(2) ? K_TEXTURE : K_PLAIN, K_MAPPED);
    c = call_begin(o, one_in(48) ? 300 + below(20) : tag);
    switch (tag) {
    case 300: case 302: /* between a buffer and a texture */
        b32(o, tag == 300 ? pick_ref(task, K_BUFFER, K_HEAP_BUFFER) : tex), b32(o, tag == 300 ? tex : pick_ref(task, K_BUFFER, K_HEAP_BUFFER));
        if (tag == 300) {
            b64(o, 0), b64(o, 256), b64(o, 256 * h), b64(o, w), b64(o, h), b64(o, 1), b64(o, 0), b64(o, 0), b64(o, 0);
        } else {
            for (int i = 0; i < 3; i++) b64(o, 0);
            b64(o, w), b64(o, h), b64(o, 1), b64(o, 0), b64(o, 256), b64(o, 256 * h);
        }
        b16(o, 0), b16(o, 0), b32(o, 0);
        break;
    case 301:
        b32(o, pick_ref(task, K_BUFFER, K_HEAP_BUFFER)), b32(o, pick_ref(task, K_BUFFER, K_HEAP_BUFFER));
        b64(o, mostly(256 * below(4))), b64(o, mostly(256 * below(4))), b64(o, mostly(256 * (1 + below(8))));
        break;
    case 303:
        b32(o, tex), b32(o, tex);
        for (int i = 0; i < 3; i++) b64(o, 0);
        b64(o, 1), b64(o, 1), b64(o, 1);
        for (int i = 0; i < 3; i++) b64(o, 0);
        b64(o, 0);
        break;
    case 306:
        b32(o, pick_ref(task, K_BUFFER, K_HEAP_BUFFER)), b64(o, mostly(256 * below(4))), b64(o, mostly(256 * (1 + below(8)))), b32(o, r64());
        break;
    default: b32(o, tag == 307 ? tex : pick_ref(task, K_FENCE, K_FENCE)), b32(o, 0); break;
    }
    call_end(o, c);
}

/* Questions about objects, answered in a buffer */
static void info_call(Bytes *o, uint32_t task) {
    static const struct { uint16_t tag; uint8_t kind; } ask[] = {
        {460, K_BUFFER}, {461, K_BUFFER}, {462, K_TEXTURE}, {462, K_MAPPED}, {463, K_HEAP}, {464, K_SAMPLER}, {468, K_DEPTH}, {451, 0}, {469, 0},
    };
    uint32_t k = below(COUNT(ask)), c = call_begin(o, one_in(48) ? 450 + below(24) : ask[k].tag), to = pick_ref(task, K_BUFFER, K_BUFFER);
    uint64_t at = one_in(3) ? odd() : one_in(2) ? 0x4000 - 8ull * below(5) : 8 * below(64);
    if (ask[k].tag == 451 || ask[k].tag == 469) {
        Image i = image();
        uint32_t from = o->n, head = ask[k].tag == 451 ? 0x20 : 0x28;
        image_put(o, &i, ask[k].tag == 469);
        if (ask[k].tag == 451) b64(o, 0);
        o->n = from + head;
    } else {
        b32(o, pick_ref(task, ask[k].kind, ask[k].kind));
        if (ask[k].tag == 460) b32(o, 0);
    }
    b32(o, to), b64(o, at);
    call_end(o, c);
}

static void pvg_exec(uint32_t task, uint32_t ch) {
    static Bytes o, cmd;
    uint32_t nres = below(8), nbuf = 1 + below(3), old = old_driver && one_in(2);
    cmd.n = 0;
    b32(&cmd, mostly(task)), b32(&cmd, mostly(nres)), b32(&cmd, mostly(nbuf));
    for (uint32_t i = 0; i < nres; i++) {
        b32(&cmd, one_in(32) ? (uint32_t)odd() : below(REFS)), b32(&cmd, below(8));
        if (old) b64(&cmd, 0), b64(&cmd, 0);
    }
    static uint32_t turn; /* the worker may still be reading the last ones */
    uint64_t at = T_COMMANDS + 0x4000ull * (turn++ % 4) + 4 * below(64);
    uint32_t more = 0, type = 0;
    for (uint32_t b = 0; b < nbuf; b++) {
        uint32_t cont = more;
        if (!cont || one_in(16)) type = one_in(24) ? below(8) : (uint32_t)PICK(0, 0, 0, 1, 2, 2, 4);
        more = b + 1 < nbuf && one_in(4);
        o.n = 0;
        if (one_in(16)) b32(&o, 16), b32(&o, 5), b64(&o, 0);
        uint32_t head = o.n;
        b32(&o, 0), b32(&o, type | cont << 8 | more << 16);
        if (type == 0 && !cont) render_pass(&o, task);
        if (type < 2 && !one_in(8)) {
            uint32_t c = call_begin(&o, type ? 208 : 116);
            b32(&o, pick_ref(task, type ? K_KERNEL : (enum Kind)PICK(K_PIPELINE, K_PATCHES, K_TILE), type ? K_KERNEL : K_PIPELINE)), call_end(&o, c);
            if (!type && one_in(2)) c = call_begin(&o, 122), b32(&o, pick_ref(task, K_BUFFER, K_BUFFER)), b64(&o, 0), b64(&o, 0), call_end(&o, c);
        }
        for (uint32_t n = 1 + below(24); n && o.n < 4000; n--) {
            if (type == 0) render_call(&o, task);
            else if (type == 1) compute_call(&o, task);
            else if (type == 2) blit_call(&o, task);
            else info_call(&o, task);
        }
        uint32_t len = (uint32_t)mostly(o.n - head - 8);
        memcpy(o.b + head, &len, 4);
        put(task_pa(task, at), o.b, o.n);
        b64(&cmd, mostly(at)), b64(&cmd, mostly(o.n));
        at += (o.n + 15) & ~15u;
    }
    channel_command(ch, old ? 0x37 : one_in(8) ? 0x45 : 0x43, cmd.b, cmd.n);
}

/* A surface's description, page list and the mapper's word about it */
static void pvg_surface(void) {
    uint32_t id = below(MAPPINGS), planes = one_in(2) ? 1 : 1 + below(4);
    uint32_t w = one_in(2) ? 64 : 1 + below(256), h = one_in(2) ? 64 : 1 + below(200);
    uint32_t fourcc = planes > 1 ? (uint32_t)PICK('420v', '444f', 'x420', '420f') : (uint32_t)PICK('BGRA', 'BGRA', 'RGhA');
    uint32_t row = (w * (fourcc == 'RGhA' ? 8 : 4) + 255) & ~255u, alloc = row * h * planes;
    uint32_t pages = (alloc + 0x3fff) >> 14, list = PG_LISTS + below(8), first = PG_DATA(below(TASKS)) + data_page(pages < 200 ? pages : 200);
    for (uint32_t i = 0; i < pages && i < 400; i++) put32(PA(list) + 4 * i, one_in(200) ? (uint32_t)odd() : (first + i) << 2 | 1);
    uint8_t d[0x400] = {0};
#define FIELD(at, type, value) ({ type v_ = (type)mostly(value); memcpy(d + (at), &v_, sizeof v_); })
    FIELD(0, uint32_t, list << 2 | 1);
    FIELD(4, uint32_t, fourcc);
    if (old_driver) {
        FIELD(0x10, uint32_t, alloc), FIELD(0x14, uint32_t, w << 8), FIELD(0x18, uint32_t, h << 8), FIELD(0x1c, uint32_t, row);
        FIELD(0x20, uint32_t, 4), FIELD(0x24, uint32_t, planes);
        for (uint32_t i = 0; i < planes && i < 4; i++) {
            uint32_t at = 0x40 + 0x40 * i;
            FIELD(at + 8, uint32_t, 0), FIELD(at + 0xc, uint32_t, i * row * h), FIELD(at + 0x10, uint32_t, row * h), FIELD(at + 0x14, uint32_t, w << 8);
            FIELD(at + 0x18, uint32_t, h << 8), FIELD(at + 0x1c, uint32_t, row), FIELD(at + 0x20, uint32_t, 1);
        }
    } else {
        FIELD(0x18, uint64_t, alloc), FIELD(0x20, uint64_t, w), FIELD(0x28, uint64_t, h), FIELD(0x30, uint64_t, row);
        FIELD(0x3e, uint8_t, planes), FIELD(0x60, uint32_t, one_in(8) ? 256 : 0);
        for (uint32_t i = 0; i < planes && i < 4; i++) {
            uint32_t at = 0x80 + 0x80 * i;
            FIELD(at + 8, uint64_t, i * row * h), FIELD(at + 0x18, uint64_t, row * h), FIELD(at + 0x20, uint64_t, w);
            FIELD(at + 0x28, uint64_t, h), FIELD(at + 0x30, uint64_t, row), FIELD(at + 0x38, uint16_t, 1);
        }
    }
#undef FIELD
    uint32_t size = old_driver ? 0x200 : 0x400;
    uint64_t at = PA(PG_DESCS) + (uint64_t)id * size;
    put(at, d, size);
    uint32_t done = (uint32_t)rd(VMAPPLE_IOSFC + 0x1020, 8), n = 1 + below(3);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t e[4] = {(uint32_t)mostly(one_in(3) ? 2 : 1 + below(3)), (uint32_t)mostly(i ? below(MAPPINGS) : id), 0, 0};
        put(PA(PG_MAPPER) + (done + i) % 64 * 16, e, 16);
    }
    wr(VMAPPLE_IOSFC + 0x1018, one_in(200) ? odd() : done + n, 8);
}

/* What a process has once it draws: some objects of every kind. */
static void objects_define(uint32_t task) {
    for (uint32_t i = 0; i < FUZZ_FUNCTIONS; i++) make_object(task, F_REF + i, K_FUNCTION);
    for (uint32_t kind = 1; kind < K_KERNEL; kind++)
        for (uint32_t i = 0; i < 3; i++) make_object(task, F_REF + FUZZ_FUNCTIONS + 3 * kind + i, (enum Kind)kind);
}

static void op_pvg(void) {
    uint32_t task = below(TASKS), ch = 1 + below(3);
    Bytes o = {.n = 0};
    if (one_in(32)) pvg_registers();
    if (one_in(broken[task] ? 8 : 48)) task_define(task), objects_define(task);
    switch (below(24)) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: { /* new objects, or others in their place */
        for (uint32_t n = 1 + below(8); n; n--) make_object(task, 1 + below(REFS - 1), (enum Kind)(1 + below(K_KERNEL - 1)));
        break;
    }
    case 7: case 8: pvg_surface(); break;
    case 9: /* gone, though the list may still have it */
        b32(&o, mostly(task));
        if (one_in(2)) b32(&o, 7), b32(&o, 16);
        b32(&o, below(REFS));
        channel_command(ch, o.n == 8 ? 0x25 : 0x28, o.b, o.n);
        break;
    case 10: { /* to or from guest memory */
        uint32_t n = 1 + below(16), sync = one_in(2);
        b32(&o, mostly(task)), b32(&o, mostly(n));
        for (uint32_t i = 0; i < n; i++) {
            b32(&o, below(REFS));
            if (!sync) b32(&o, r64() & 0x01010101);
        }
        channel_command(ch, sync ? (one_in(2) ? 0x35 : 0x3e) : 0x34, o.b, o.n);
        break;
    }
    case 11:
        if (one_in(4)) {
            b32(&o, mostly(task));
            channel_command(ch, 0x20, o.b, o.n);
        }
        task_define(task);
        if (one_in(2)) objects_define(task);
        break;
    case 12: { /* the pointer: its image, whether it shows, where it is */
        uint32_t w = 1 + below(one_in(8) ? 512 : 64), h = 1 + below(one_in(8) ? 512 : 64);
        b32(&o, 0), b32(&o, 0), b64(&o, mostly(T_DATA_PAGE << 14)), b64(&o, w * h * 4), b64(&o, mostly(w * 4));
        b16(&o, mostly(w)), b16(&o, mostly(h)), b16(&o, mostly(below(w))), b16(&o, mostly(below(h))), b32(&o, 0);
        channel_command(4, 4, o.b, o.n);
        uint32_t show[2] = {0, below(2)};
        channel_command(4, 5, show, 8);
        break;
    }
    case 13:
        put32(PA(PG_DISPLAY) + 0xe00, one_in(8) ? (uint32_t)odd() : below(2000) | below(1200) << 16);
        put32(PA(PG_DISPLAY) + 0xe04, below(2));
        wr(VMAPPLE_GFX + 0x1220, 0, 4);
        break;
    case 14: { /* the display: its page, then an answer to its mode list */
        uint32_t a[2] = {0, (uint32_t)mostly(PG_DISPLAY)};
        if (one_in(4)) channel_command(4, 1, a, 8);
        a[1] = get32(PA(PG_DISPLAY) + 0x200);
        channel_command(4, 2, a, 8);
        put32(PA(PG_DISPLAY) + 0x104, 0xc);
        break;
    }
    case 15: case 16: /* a swap */
        b32(&o, 0), b32(&o, 0), b64(&o, mostly(below(MAPPINGS))), b64(&o, one_in(4) ? odd() : 0x4000), b64(&o, 0xc00), b32(&o, 256), b32(&o, r64());
        channel_command(4, 8, o.b, one_in(16) ? 16 + 4 * below(7) : o.n);
        break;
    case 17:
        for (int i = 0; i < 12; i++) b32(&o, odd());
        channel_command(1 + below(CHANNELS), one_in(2) ? below(0x50) : (uint32_t)r64() & 0xffff, o.b, 4 * below(13));
        break;
    default: pvg_exec(task, ch); break;
    }
}

/* ---- the boot ROM's block and USB channels ---- */

static void op_bdif(void) {
    uint64_t req = MISC_AT + 64 * below(16), at = VMAPPLE_BDOOR;
    struct { uint64_t at; uint32_t len, flags; } r[5];
    if (one_in(3)) {
        at += 0x100000;
        wr(at + 0x400, 1, 4);
        wr(at + 0x410, mostly(below(2)), 4);
        uint32_t n = 1 + below(5);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t len = one_in(3) ? 2 + below(6) : below(4096);
            uint64_t buf = MISC_AT + 0x10000 + below(0x10000);
            put32(buf, 1 + below(5) | below(4) << 8);
            r[i].at = buffer_at(buf, len), r[i].len = length_of(len);
            r[i].flags = 1 | (uint32_t)(i + 1 < n ? 1 : 0) << 16 | below(2) << 17;
        }
    } else {
        HvDisk *d = one_in(2) ? &root_disk : &aux_disk;
        at += d == &aux_disk ? 0x10000 : 0;
        uint64_t sec = MISC_AT + 0x1000, data = MISC_AT + 0x10000;
        uint32_t command[4] = {(uint32_t)mostly(1), 0, (uint32_t)(one_in(6) ? d->size / 512 - below(4) : mostly(below((uint32_t)(d->size / 512)))), 0};
        uint32_t len = one_in(8) ? below(200000) : 512 * (1 + below(64));
        put(sec, command, 16);
        r[0].at = buffer_at(sec, 16), r[0].len = (uint32_t)mostly(16), r[0].flags = 0x10001;
        r[1].at = buffer_at(data, len), r[1].len = length_of(len), r[1].flags = (uint32_t)mostly(one_in(2) ? 0x00030001 : 0x00010001);
        r[2].at = buffer_at(sec + 0x100, 1), r[2].len = 1, r[2].flags = 0x20001;
    }
    put(req, r, at >= VMAPPLE_BDOOR + 0x100000 ? sizeof r : 48);
    wr(at + 0x408, buffer_at(req, 48), 8);
}

/* ---- AES ---- */

static void fifo(uint32_t v) { wr(VMAPPLE_AES_1 + 0x200, v, 4); }

static void op_aes(void) {
    static const uint8_t key_words[4] = {4, 6, 8, 8};
    if (one_in(16)) wr(VMAPPLE_AES_1 + PICK(0xc, 0x18, 0x1c, 0x20, 0x24, 0x30), odd(), 4);
    uint32_t bits = below(4);
    fifo(1u << 28 | below(2) << 27 | (uint32_t)mostly(below(4)) << 24 | bits << 22 | below(2) << 20 | below(4) << 16);
    for (uint32_t i = 0; i < key_words[bits]; i++) fifo((uint32_t)r64());
    fifo(2u << 28 | below(4) << 26);
    for (int i = 0; i < 4; i++) fifo((uint32_t)r64());
    uint32_t len = one_in(8) ? (uint32_t)odd() & 0xffffff : 16 * (1 + below(256));
    uint64_t from = buffer_at(MISC_AT + 0x40000 + below(0x10000), len), to = buffer_at(MISC_AT + 0x60000 + below(0x10000), len);
    fifo(5u << 28 | below(2) << 27 | below(4) << 25 | len);
    fifo((uint32_t)(from >> 32) << 16 | (uint32_t)(to >> 32 & 0xffff));
    fifo((uint32_t)from), fifo((uint32_t)to);
    if (one_in(2)) fifo(6u << 28 | below(4) << 26), fifo((uint32_t)buffer_at(MISC_AT + 0x80000, 16));
    fifo(one_in(8) ? (uint32_t)r64() : 8u << 28 | 1u << 27);
    rd(VMAPPLE_AES_1 + 4 * below(0x90), 4);
    if (one_in(4)) rd(VMAPPLE_AES_2 + 4 * below(0x100), 4);
}

/* ---- Metal libraries ---- */

static struct { uint8_t *b; size_t pos, cap; int vary; } bs; /* a bitstream being written */

static void bits(uint64_t v, unsigned n) {
    for (unsigned i = 0; i < n && bs.pos < bs.cap; i++, bs.pos++)
        if (v >> i & 1) bs.b[bs.pos >> 3] |= (uint8_t)(1u << (bs.pos & 7));
}
static void vbr(uint64_t v, unsigned n) {
    if (bs.vary && one_in(400)) v = odd();
    for (; v >> (n - 1); v >>= n - 1) bits((v & ((1ull << (n - 1)) - 1)) | 1ull << (n - 1), n);
    bits(v, n);
}
static void bits_align(void) { bs.pos = (bs.pos + 31) & ~(size_t)31; }
static size_t block_begin(unsigned outer, unsigned id, unsigned width) {
    bits(1, outer), vbr(id, 8), vbr(width, 4), bits_align();
    size_t at = bs.pos;
    bs.pos += 32;
    return at;
}
static void block_end(size_t at, unsigned width) {
    bits(0, width), bits_align();
    uint64_t end = bs.pos, words = bs.vary && one_in(60) ? odd() : (end - at - 32) / 32;
    bs.pos = at, bits(words, 32), bs.pos = end;
}
static void record(unsigned width, unsigned code, unsigned n, const uint64_t *v) {
    bits(3, width), vbr(code, 6), vbr(n, 6);
    for (unsigned i = 0; i < n; i++) vbr(v[i], 6);
}
static void record_text(unsigned width, unsigned code, const char *s) {
    uint64_t v[64];
    unsigned n = 0;
    for (; s[n]; n++) v[n] = (uint8_t)s[n];
    record(width, code, n, v);
}
#define RECORD(width, code, ...) record(width, code, sizeof((uint64_t[]){__VA_ARGS__}) / 8, (uint64_t[]){__VA_ARGS__})

/* One function's bitcode: as much of a module as devices/metallib.c reads. */
static uint32_t bitcode_make(uint8_t *out, uint32_t cap) {
    static const char triple[] = "air64_v27-apple-macosx15.0.0";
    memset(out, 0, cap);
    memcpy(out, "BC\xC0\xDE", 4);
    bs.b = out, bs.pos = 32, bs.cap = cap * 8ull;
    size_t module = block_begin(2, 8, 3);
    if (one_in(2)) { /* an abbreviation for the constants' integers, through BLOCKINFO */
        size_t info = block_begin(3, 0, 3);
        RECORD(3, 1, 11);
        bits(2, 3), vbr(2, 5), bits(1, 1), vbr(4, 8), bits(0, 1), bits(2, 3), vbr(8, 5);
        block_end(info, 3);
    }
    if (one_in(2)) record_text(3, 2, triple);
    else { /* through an abbreviation: a literal code, then an array of 8-bit characters */
        bits(2, 3), vbr(3, 5), bits(1, 1), vbr(2, 8), bits(0, 1), bits(3, 3), bits(0, 1), bits(1, 3), vbr(8, 5);
        bits(4, 3), vbr(sizeof triple - 1, 6);
        for (const char *c = triple; *c; c++) bits((uint8_t)*c, 8);
    }
    size_t types = block_begin(3, 17, 3);
    RECORD(3, 1, 2), RECORD(3, 7, 32), RECORD(3, 16, 0);
    block_end(types, 3);
    size_t constants = block_begin(3, 11, 3);
    static const uint8_t values[] = {2, 7, 0, 6, 3, 1};
    RECORD(3, 1, 0);
    for (unsigned i = 0; i < sizeof values; i++) RECORD(3, 4, values[i] * 2u);
    block_end(constants, 3);
    size_t metadata = block_begin(3, 15, 3);
    if (one_in(4)) { /* strings: a count, an offset and a blob, through an abbreviation */
        bits(2, 3), vbr(4, 5), bits(1, 1), vbr(35, 8), bits(0, 1), bits(2, 3), vbr(6, 5), bits(0, 1), bits(2, 3), vbr(6, 5), bits(0, 1), bits(5, 3);
        bits(4, 3), vbr(0, 6), vbr(4, 6), vbr(4, 6), bits_align(), bits(r64(), 32), bits_align();
    }
    for (unsigned i = 0; i < sizeof values; i++) RECORD(3, 2, 0, i);
    RECORD(3, 3, 1, 2, 3), RECORD(3, 3, 1, 5, 1, 3); /* 2.7.0, and "Metal" 3.2.0: ids + 1 of the values above */
    record_text(3, 4, "air.version"), RECORD(3, 10, 6);
    record_text(3, 4, "air.language_version"), RECORD(3, 10, 7);
    block_end(metadata, 3);
    block_end(module, 3);
    return (uint32_t)(bs.pos / 8);
}

static uint32_t metallib_make(uint8_t *out, uint32_t cap, int vary) {
    static uint8_t code[1024];
    Bytes o = {.n = 0};
    bs.vary = vary;
    uint32_t n = bitcode_make(code + 20, sizeof code - 20), from = 20;
    if (one_in(2)) { /* the wrapper */
        uint32_t w[5] = {0x0B17C0DE, 0, 20, n, 0};
        memcpy(code, w, 20);
        from = 0, n += 20;
    }
#define VARY(v) (vary ? mostly(v) : (v))
    uint32_t functions = vary ? 1 + below(3) : 1, list = 88, entry = 4 + 6 + 2 + 6 + 1 + 6 + 32 + 6 + 8 + 6 + 24 + 6 + 8 + 4;
    uint32_t info_at = list + 4 + functions * entry, code_at = info_at + 8, size = code_at + n;
    b_put(&o, "MTLB", 4), b16(&o, 0x8001), b16(&o, 2), b16(&o, 8), b16(&o, 0x8100), b16(&o, 15), b16(&o, 0);
    b64(&o, VARY(size)), b64(&o, VARY(list)), b64(&o, VARY(functions * entry));
    b64(&o, VARY(info_at)), b64(&o, 8), b64(&o, info_at), b64(&o, VARY(8)), b64(&o, VARY(code_at)), b64(&o, VARY(n));
    b32(&o, VARY(functions));
    for (uint32_t i = 0; i < functions; i++) {
        b32(&o, VARY(entry));
        b_put(&o, "NAME", 4), b16(&o, VARY(2)), b_put(&o, "f", 2);
        b_put(&o, "TYPE", 4), b16(&o, 1), b_put(&o, &(uint8_t){(uint8_t)below(vary ? 10 : 3)}, 1);
        b_put(&o, "HASH", 4), b16(&o, 32), b64(&o, 0), b64(&o, 0), b64(&o, 0), b64(&o, 0);
        b_put(&o, "MDSZ", 4), b16(&o, 8), b64(&o, VARY(n));
        b_put(&o, "OFFT", 4), b16(&o, 24), b64(&o, 0), b64(&o, 0), b64(&o, VARY(0));
        b_put(&o, "VERS", 4), b16(&o, VARY(8)), b16(&o, 2), b16(&o, 7), b16(&o, 3), b16(&o, 2);
        b_put(&o, "ENDT", 4);
    }
    b32(&o, VARY(8)), b_put(&o, "ENDT", 4); /* every function's metadata: none */
#undef VARY
    b_put(&o, code + from, n);
    if (vary)
        for (uint32_t k = below(4); k; k--) o.b[below(o.n)] = (uint8_t)(one_in(2) ? r64() : odd());
    if (o.n > cap) o.n = cap;
    memcpy(out, o.b, o.n);
    return o.n;
}

static void op_metallib(void) {
    static uint8_t lib[4096];
    for (int i = 0; i < 4; i++) {
        uint32_t n = metallib_make(lib, sizeof lib, 1);
        if (one_in(8)) n = below(n + 1);
        uint8_t *exact = malloc(n ? n : 1); /* its own allocation, so that a byte past the end is caught */
        memcpy(exact, lib, n);
        const char *why;
        hv_metallib_ok(exact, n);
        hv_metallib_relabel(exact, n, 1 + (int)below(3), &why);
        hv_metallib_ok(exact, n);
        free(exact);
    }
}

/* ---- the host's side, the interrupt controller, time ---- */

static void op_host(void) {
    static uint8_t frame[2048], sound[16384];
    switch (below(12)) {
    case 0: hv_xhci_key_linux(board.usb, (uint16_t)below(300), one_in(2)); break;
    case 1: hv_xhci_key(board.usb, (uint8_t)r64(), one_in(2)); break;
    case 2: case 3:
        hv_xhci_touch(board.usb, (int)below(12), (int)below(4), (int)below(8000) - 100, (int)below(8000) - 100, (uint32_t)r64());
        if (one_in(2)) hv_xhci_touch_frame(board.usb, (uint32_t)r64());
        if (one_in(8)) hv_xhci_touch_button(board.usb, one_in(2));
        break;
    case 4: hv_xhci_mouse(board.usb, (int)below(200000) - 100000, (int)below(200) - 100, (int)below(400) - 200, (int)below(400) - 200);
        if (one_in(4)) hv_xhci_mouse_buttons(board.usb, (unsigned)r64());
        break;
    case 5: hv_virtio_input_send(one_in(2) ? board.keyboard : board.mouse, (uint16_t)below(4), (uint16_t)below(300), (int32_t)r64()); break;
    case 6: {
        const uint8_t *frames[8];
        uint32_t lens[8], n = 1 + below(8);
        for (uint32_t i = 0; i < n; i++) frames[i] = frame, lens[i] = 14 + below(1501);
        hv_dev_lock(&m);
        if (one_in(2)) hv_virtio_net_receive(board.net, frame, lens[0]);
        else hv_virtio_net_receive_batch(board.net, frames, lens, (int)n);
        if (one_in(16)) hv_virtio_net_set_link(board.net, one_in(2));
        hv_dev_unlock(&m);
        break;
    }
    case 7: hv_virtio_snd_pull(board.snd, sound, below(sizeof sound)); break;
    case 8: hv_virtio_balloon_set_target(board.balloon, (uint64_t)below(64) << 20); break;
    case 9: case 10: {
        HvVusbMsg got;
        if (!board.vusb) break;
        if (one_in(2)) hv_vusb_send(board.vusb, (uint8_t)(1 + below(3)), (uint8_t)below(4), frame, below(sizeof frame));
        else hv_vusb_send_in(board.vusb, (uint8_t)(0x80 | below(4)), below(65536));
        if (hv_vusb_recv(board.vusb, 0xff, &got, 0) == 1) free(got.data);
        if (one_in(32)) hv_vusb_flush(board.vusb);
        break;
    }
    default: {
        static uint8_t picture[64 * 64 * 4], glyph[512 * 512 * 4];
        HvPvgCursor c;
        if (one_in(4)) hv_pvg_lite_set_mode_density(640 + below(3500), 480 + below(2000), (float)below(12));
        hv_pvg_lite_snapshot(board.pvg, picture, 1 + below(64), 1 + below(64));
        hv_pvg_lite_cursor(board.pvg, glyph, one_in(2) ? sizeof glyph : below(4096), &c);
        if (one_in(8)) hv_pvg_lite_quiesce(board.pvg);
        break;
    }
    }
}

static void op_gic(void) {
#define ICC(op1, crm, op2) (3u << 14 | (op1) << 11 | 12u << 7 | (crm) << 3 | (op2))
    static const uint32_t regs[] = {ICC(0, 12, 0), ICC(0, 12, 1), ICC(0, 12, 2), ICC(0, 12, 3), ICC(0, 12, 4), ICC(0, 12, 5), ICC(0, 12, 7),
                                    ICC(0, 11, 1), ICC(0, 11, 3), ICC(0, 11, 5), ICC(0, 9, 0), ICC(0, 8, 4), 3u << 14 | 4u << 7 | 6u << 3};
#undef ICC
    uint32_t reg = one_in(16) ? (uint32_t)r64() & 0xffff : regs[below(COUNT(regs))];
    if (one_in(2)) m.icc_read(&m, &cpu, reg);
    else m.icc_write(&m, &cpu, reg, one_in(2) ? below(1024) : odd());
    if (one_in(4)) wr(VMAPPLE_GIC_DIST, 3, 4), wr(VMAPPLE_GIC_DIST + 0x100 + 4 * below(8), 0xffffffff, 4), m.icc_write(&m, &cpu, regs[12], 0xff);
    wr(VMAPPLE_GIC_DIST + (one_in(4) ? 0x6000 : 0x80) + below(0xf00) / 4 * 4, odd(), 4);
    wr(VMAPPLE_GIC_MSI + 0x40, VMAPPLE_MSI_BASE + mostly(below(VMAPPLE_MSI_COUNT)), 4);
}

static void op_tick(void) { m.tick(&m, &cpu); }

static const struct { const char *name; void (*run)(void); uint32_t weight; } drivers[] = {
    {"mmio", op_mmio, 10}, {"virtio", op_virtio, 24}, {"xhci", op_xhci, 14}, {"pvg", op_pvg, 34}, {"bdif", op_bdif, 5},
    {"aes", op_aes, 4},    {"metallib", op_metallib, 5}, {"tick", op_tick, 8}, {"host", op_host, 12}, {"gic", op_gic, 3},
};

/* ---- a seed ---- */

static int make_disk(const char *path, uint64_t size) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int bad = ftruncate(fd, (off_t)size);
    close(fd);
    return bad;
}

static void ignore_output(void *opaque, uint8_t c) { (void)opaque, (void)c; }
static void ignore_frame(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    uint64_t sum = 0; /* read all of it, as a network would */
    for (uint32_t i = 0; i < len; i++) sum += frame[i];
    __asm__ volatile("" : : "r"(sum));
}

static int seed_begin(void) {
    HvCfgParams cfg = {.nr_cpus = 1, .ecid = 0x1234, .mac_en0 = {2, 0, 0, 0x12, 0x34, 0x56}, .run_installer1 = 1, .seed = 1};
    static const uint8_t mac[6] = {2, 0, 0, 0x12, 0x34, 0x56};
    if (hv_machine_init(&m, 4 << 20) || hv_vmapple_create(&board, &m, &cpu, RAM_SIZE, &root_disk, &aux_disk, &cfg, mac)) return -1;
    hv_vmapple_reset_cpu(&board);
    board.uart->output = ignore_output;
    board.net->transmit = ignore_frame;
    hv_pvg_lite_set_mode_density(1920, 1080, 0);
    for (int i = 0; i < RECENT; i++) atomic_store(&recent[i], 0);
    nrecent = nbars = snd_step = 0;
    for (int d = 0; d < V_DEVICES; d++) {
        vdev[d].cfg = pci_find(vids[d].vendor, vids[d].device, vids[d].nth);
        if (!vdev[d].cfg) return -1;
        vdev[d].bar = VMAPPLE_PCIE_MMIO + 0x100000ull * (uint64_t)(d + 1);
        bars[nbars] = vdev[d].bar, bar_sizes[nbars++] = 0x4000;
        virtio_setup(d);
    }
    if (!(xcfg = pci_find(0x1b36, 0x000d, 0))) return -1;
    bars[nbars] = X_BAR, bar_sizes[nbars++] = 0x4000;
    pvg_setup();
    for (uint32_t t = 0; t < TASKS; t++) objects_define(t);
    return 0;
}

static uint64_t option(int argc, char **argv, int i, uint64_t otherwise) { return argc > i ? strtoull(argv[i], NULL, 0) : otherwise; }

int main(int argc, char **argv) {
    uint64_t first = option(argc, argv, 1, 1), count = option(argc, argv, 2, 0), ops = option(argc, argv, 3, 2000), seconds = option(argc, argv, 4, 60);
    const char *e = getenv("HV_RANDOM_RACE"), *only = getenv("HV_RANDOM_ONLY"), *dir = getenv("HV_TEST_WORK");
    race = !(e && !strcmp(e, "0"));
    const char *ci = getenv("CI"), *gpu = getenv("HV_RANDOM_GPU");
    int graphics = (ci && *ci) || (gpu && !strcmp(gpu, "1"));
    if (!graphics) {
        int asked = only && strstr(only, "pvg");
        printf("fuzz_devices: %s: it uses this Mac's own GPU. HV_RANDOM_GPU=1 runs it, on a Mac that nobody is using.\n",
               asked ? "pvg is not run here" : "without pvg");
        fflush(stdout);
        if (asked) return 1;
        setenv("HV_PVG_NO_METAL", "1", 1); /* the other drivers write to any register, the graphics device's too */
    }
    if (!dir || !*dir) dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";

    setenv("HV_RAM_NO_LEDGER", "1", 1); /* RAM through mmap, which is what has the guards */
    unsetenv("HV_RAM_FILE");
    setenv("HV_BALLOON", "0", 1);
    setenv("HV_PVG_ARCHIVE", "0", 1);   /* the user's saved pipelines are not ours to touch */
    if (!race) setenv("HV_PVG_SYNC", "1", 1);

    char root[1024], aux[1024], messages[1024];
    snprintf(root, sizeof root, "%s/hv-random-root-%d.img", dir, getpid());
    snprintf(aux, sizeof aux, "%s/hv-random-aux-%d.img", dir, getpid());
    snprintf(messages, sizeof messages, "%s/hv-random-log-%d", dir, getpid());
    if (make_disk(root, 1 << 20) || make_disk(aux, 256 << 10) || hv_disk_open(&root_disk, root, 0, 0) || hv_disk_open(&aux_disk, aux, 16384, 0)) {
        printf("cannot create test disks in %s\n", dir);
        return 1;
    }
    unlink(root), unlink(aux); /* open files outlive their names, however this ends */

    if (!getenv("HV_RANDOM_VERBOSE")) {
        report_fd = dup(2);
        log_fd = open(messages, O_RDWR | O_CREAT | O_TRUNC | O_APPEND, 0644);
        unlink(messages);
        if (report_fd < 0 || log_fd < 0) return 1;
        dup2(log_fd, 2);
        __sanitizer_set_report_fd((void *)(intptr_t)report_fd);
    }
    __sanitizer_set_death_callback(on_death);

    /* The library the drivers vary has to be one that devices/metallib.c reads to the end: stage 2 changes the triple in the
       bitcode as well as the header, stage 3 the two versions in its metadata. */
    static uint8_t lib[4096], copy[4096];
    for (int i = 0; i < 16; i++) {
        const char *why = NULL;
        uint32_t n = metallib_make(lib, sizeof lib, 0);
        int changed[3];
        for (int stage = 1; stage <= 3; stage++) {
            memcpy(copy, lib, n);
            changed[stage - 1] = hv_metallib_relabel(copy, n, stage, &why);
        }
        if (why || changed[1] <= changed[0] || changed[2] != changed[1] + 2) {
            say("fuzz_devices: the sample Metal library is not understood: %d, %d, %d changes, %s\n", changed[0], changed[1], changed[2],
                why ? why : "no reason");
            return 1;
        }
    }

    static const uint32_t refs[FUZZ_FUNCTIONS] = {F_REF, F_REF + 1, F_REF + 2, F_REF + 3, F_REF + 4};
    if (graphics) {
        if (fuzz_pipelines_make(&pipelines, refs)) say("fuzz_devices: no pipelines from this Metal: draws and dispatches are not reached\n");
        else fuzz_pipelines_only(&pipelines);
    }

    double start = now(), stall = getenv("HV_RANDOM_STALL") ? atof(getenv("HV_RANDOM_STALL")) : 30;
    pthread_t dog, other;
    main_thread = pthread_self();
    pthread_create(&dog, NULL, watchdog, &stall);

    uint32_t weight[COUNT(drivers)], total = 0;
    for (size_t i = 0; i < COUNT(drivers); i++) {
        const char *at = only ? strstr(only, drivers[i].name) : "";
        if (!graphics && drivers[i].run == op_pvg) at = NULL;
        total += weight[i] = at ? drivers[i].weight : 0;
    }
    if (!total) {
        say("fuzz_devices: HV_RANDOM_ONLY=%s names no driver\n", only);
        return 1;
    }
    uint64_t ran = 0, done = 0;
    for (seed = first; !count || seed < first + count; seed++, ran++) {
        if (seconds && now() - start >= (double)seconds) break;
        say("seed %llu\n", (unsigned long long)seed);
        if (log_fd >= 0) ftruncate(log_fd, 0);
        rng.s = seed * 0x2545f4914f6cdd1dull;
        atomic_store(&steps, 0);
        atomic_store(&doing, "setting up");
        if (seed_begin()) {
            say("fuzz_devices: no board\n");
            return 1;
        }
        if (race) atomic_store(&racing, 1), pthread_create(&other, NULL, racer, &seed);
        for (uint64_t i = 0; i < ops; i++, done++) {
            if (seconds && now() - start >= (double)seconds) break;
            uint32_t k = 0;
            for (uint32_t at = below(total); at >= weight[k]; k++) at -= weight[k];
            atomic_store(&doing, drivers[k].name);
            atomic_fetch_add(&steps, 1);
            drivers[k].run();
        }
        atomic_store(&doing, "shutting down");
        if (race) atomic_store(&racing, 0), pthread_join(other, NULL);
        hv_vmapple_destroy(&board);
        hv_machine_free(&m);
    }
    say("fuzz_devices: %llu seeds from %llu, %llu operations, %.0f s, no reports\n", (unsigned long long)ran, (unsigned long long)first,
        (unsigned long long)done, now() - start);
    return 0;
}

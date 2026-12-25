/* The graphics device's rings, swaps and mapper (devices/pvg_lite.c) on commands, indices and offsets at their limits and
   past them. The device is built into this test, unoptimized so that each read in the source is a read of memory, over a
   small stand-in for its Metal side (the hv_pvg_metal functions). Guest RAM lies between pages that cannot be read. */
#pragma clang optimize off
#include "../devices/pvg_lite.c"

#include <signal.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#define CHECK(ok, ...)                                                                         \
    do {                                                                                       \
        if (!(ok)) {                                                                           \
            fprintf(stderr, "FAIL %s:%d: %s: ", __func__, __LINE__, #ok);                      \
            fprintf(stderr, __VA_ARGS__), fputc('\n', stderr);                                 \
            exit(1);                                                                           \
        }                                                                                      \
    } while (0)

/* ---- the machine: RAM from RAM_PA, the two register windows, and an interrupt controller to raise ---- */

enum { PAGE = 0x4000, PAGES = 64, GFX = 0x30200000, IOSFC = 0x30210000 };
enum { P_DISPLAY = 0, P_ROOT = 1, P_FIFO = 2, P_TABLES = 4, P_RINGS = 8, P_MAPPER = 16, P_TASK = 20, P_LAST = PAGES - 1 };
#define RAM_PA 0x70000000ull
#define PAGE_NO(page) ((uint32_t)(RAM_PA >> 14) + (uint32_t)(page))
#define PAGE_PA(page) (RAM_PA + (uint64_t)(page) * PAGE)

static HvMachine machine;
static HvPvgLite *lite;
static uint8_t *mem;

static uint32_t *words(uint32_t page) { return (uint32_t *)(void *)(mem + (size_t)page * PAGE); }
static void wr32(uint64_t pa, uint32_t v) { hv_phys_write(&machine, pa, &v, 4); }
static void wr64(uint64_t pa, uint64_t v) { hv_phys_write(&machine, pa, &v, 8); }
static uint32_t rd32(uint64_t pa) { uint32_t v = 0; hv_phys_read(&machine, pa, &v, 4); return v; }
static uint64_t rd64(uint64_t pa) { uint64_t v = 0; hv_phys_read(&machine, pa, &v, 8); return v; }

/* ---- the Metal side: notes what it is given ---- */

static uint64_t queued; /* what it says is waiting */
static uint32_t submits, submitted_op, unmaps, unmapped;

static HvPvgMetal *const some_metal = (HvPvgMetal *)&machine; /* only compared with NULL and passed back */
HvPvgMetal *hv_pvg_metal_create(HvPvgLite *l) { (void)l; return NULL; }
void hv_pvg_metal_destroy(HvPvgMetal *m) { (void)m; }
void hv_pvg_metal_submit(HvPvgMetal *m, HvPvgLite *l, uint32_t ch, uint32_t *cmd, uint32_t len) {
    (void)m, (void)l, (void)ch, (void)len;
    submits++, submitted_op = cmd[0] & 0xffff;
    free(cmd);
}
uint64_t hv_pvg_metal_queued(HvPvgMetal *m) { (void)m; return queued; }
void hv_pvg_metal_unmap(HvPvgMetal *m, uint32_t mapping) { (void)m; unmaps++, unmapped = mapping; }
int hv_pvg_metal_snapshot(HvPvgMetal *m, uint8_t *b, uint32_t w, uint32_t h) { (void)m, (void)b, (void)w, (void)h; return -1; }
int hv_pvg_metal_cursor(HvPvgMetal *m, uint8_t *g, size_t n, HvPvgCursor *o) { (void)m, (void)g, (void)n, (void)o; return -1; }
int hv_pvg_metal_frame(HvPvgMetal *m, const uint8_t **p, uint32_t *w, uint32_t *h) { (void)m, (void)p, (void)w, (void)h; return -1; }
void hv_pvg_metal_cursor_moved(HvPvgMetal *m) { (void)m; }
void hv_pvg_metal_set_layer(HvPvgMetal *m, void *layer) { (void)m, (void)layer; }
uint64_t hv_pvg_metal_gpu_frames(HvPvgMetal *m) { (void)m; return 0; }
void hv_pvg_metal_quiesce(HvPvgMetal *m) { (void)m; }
size_t hv_pvg_metal_display_state(HvPvgMetal *m, void *o, size_t n) { (void)m, (void)o, (void)n; return 0; }
void hv_pvg_metal_set_display_state(HvPvgMetal *m, const void *in, size_t n) { (void)m, (void)in, (void)n; }

static void use_metal(int on) {
    lite->metal_tried = 1;
    atomic_store(&lite->metal, on ? some_metal : NULL);
    queued = 0, submits = submitted_op = unmaps = unmapped = 0;
}

/* ---- memory that cannot be read, and a page whose words change between reads ---- */

static uint8_t *changing;                /* its first word is another one at each read; the others are as written */
static uint32_t changing_word[2], reads; /* what the first read gets, and later ones */
static uint32_t other_word;

static void on_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    ucontext_t *u = context;
    uintptr_t at = (uintptr_t)info->si_addr - (uintptr_t)changing;
    if (!changing || at >= PAGE) {
        static const char text[] = "FAIL memory outside the guest's, or past a command, was used\n";
        write(2, text, sizeof text - 1);
        _exit(1);
    }
    uint32_t insn = *(const uint32_t *)(uintptr_t)u->uc_mcontext->__ss.__pc, to = insn & 31;
    if ((insn & 0xffc00000) != 0xb9400000 || to > 28) { /* LDR Wt, [Xn, #imm]: how the compiler reads a word here */
        static const char text[] = "FAIL the word that changes was not read by a plain load\n";
        write(2, text, sizeof text - 1);
        _exit(1);
    }
    u->uc_mcontext->__ss.__x[to] = at ? other_word : changing_word[reads++ != 0];
    u->uc_mcontext->__ss.__pc += 4;
}

/* n bytes that end where readable memory does */
static uint8_t *tail(uint32_t n) {
    static uint8_t *pages;
    if (!pages) {
        pages = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(pages != MAP_FAILED && !mprotect(pages + PAGE, PAGE, PROT_NONE), "no guard page");
    }
    memset(pages, 0, PAGE);
    return pages + PAGE - n;
}

/* ---- swaps ---- */

static void set_display_page(void) {
    uint32_t cmd[5] = {1, 20, 0, 0, PAGE_NO(P_DISPLAY)};
    hv_pvg_lite_command(lite, cmd, sizeof cmd);
    CHECK(hv_pvg_lite_display_page(lite) == mem, "no display page");
}

static void swap(uint32_t *cmd, uint32_t len, uint32_t mapping, const uint32_t gamma[6]) {
    uint32_t whole[13] = {8, len, 0, 0, 0, mapping, 0};
    if (gamma) memcpy(whole + 7, gamma, 24);
    memcpy(cmd, whole, len);
    hv_pvg_lite_command(lite, cmd, len);
}

static void test_swaps(void) {
    set_display_page();
    uint32_t *d = words(P_DISPLAY), none[6] = {0}, gamma[6] = {0x100, 0, 0xc00, 0, 256, 0x1234};
    for (uint32_t len = 28; len <= 52; len += 4) {
        memset(d + 0xf80 / 4, 0xa5, 24);
        uint32_t before = d[0xf98 / 4], given[6] = {0};
        memcpy(given, gamma, len - 28);
        swap((uint32_t *)(void *)tail(len), len, 7, gamma);
        CHECK(!memcmp(d + 0xf80 / 4, given, 24), "gamma words of a swap of %u bytes", len);
        CHECK(d[0xf98 / 4] == before + 1 && d[0xfb0 / 4] == 7, "a swap of %u bytes was not counted", len);
    }
    uint32_t before = d[0xf98 / 4];
    swap((uint32_t *)(void *)tail(24), 24, 9, NULL);
    CHECK(d[0xf98 / 4] == before && d[0xfb0 / 4] == 7, "a swap without its mapping");
    swap((uint32_t *)(void *)tail(28), 28, 9, NULL);
    CHECK(!memcmp(d + 0xf80 / 4, none, 24) && d[0xfb0 / 4] == 9, "a swap without gamma words");
    puts("swaps: ok");
}

/* The display page is the first of RAM here: nothing readable lies before it. */
static void test_gamma_offsets(void) {
    set_display_page();
    static const uint64_t offs[] = {0 - 64ull, 0 - 1ull, 0 - 32ull, PAGE - 64, PAGE - 63, PAGE, 1};
    for (uint32_t i = 0; i < sizeof offs / sizeof *offs; i++) {
        uint32_t gamma[6] = {(uint32_t)offs[i], (uint32_t)(offs[i] >> 32), 64, 0, 1, i};
        uint32_t before = words(P_DISPLAY)[0xf98 / 4];
        swap((uint32_t *)(void *)tail(52), 52, 1, gamma);
        CHECK(words(P_DISPLAY)[0xf98 / 4] == before + 1, "offset %llx", (unsigned long long)offs[i]);
    }
    puts("gamma offsets: ok");
}

/* ---- the root ring ---- */

/* length bytes from off in the FIFO buffer, with the read index at 0 */
static void root_ring(uint32_t off, uint32_t length) {
    wr32(GFX + 0x1030, PAGE_NO(P_FIFO));
    wr32(GFX + 0x1010, off);
    wr32(GFX + 0x1004, off + length);
    lite->root_rp = 0;
}

static void test_root_ring(void) {
    use_metal(0);
    root_ring(PAGE, PAGE);
    uint32_t *stamp = words(P_FIFO), *ring = words(P_FIFO + 1);
    for (uint32_t i = 0; i < PAGE / 16; i++) ring[4 * i] = 0, ring[4 * i + 1] = 16, ring[4 * i + 2] = i + 1, ring[4 * i + 3] = 0;

    *stamp = 0;
    wr32(GFX + 0x1008, PAGE);
    CHECK(rd32(GFX + 0x100c) == PAGE && *stamp == PAGE / 16, "a full ring: read index %x, stamp %u", rd32(GFX + 0x100c), *stamp);
    static const uint32_t wrong[] = {2, 15, 17, PAGE + 16, 0x80000000, 0xfffffff0};
    for (uint32_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        lite->root_rp = 0, *stamp = 0;
        wr32(GFX + 0x1008, wrong[i]);
        CHECK(rd32(GFX + 0x100c) == wrong[i], "write index %x: read index %x", wrong[i], rd32(GFX + 0x100c));
        CHECK(*stamp == (wrong[i] == 17 ? 1u : 0u), "write index %x: stamp %u", wrong[i], *stamp);
    }
    /* across the end of the index's 32 bits */
    lite->root_rp = 0xfffffff0, *stamp = 0;
    wr32(GFX + 0x1008, 16);
    CHECK(rd32(GFX + 0x100c) == 16 && *stamp == 1, "indices past 2^32: read index %x, stamp %u", rd32(GFX + 0x100c), *stamp);
    puts("root ring: ok");
}

static void test_task_ids(void) {
    use_metal(0);
    static const uint32_t ids[] = {0, 2, 3, 1022, 1023, 1024, 0xffffffff};
    for (uint32_t i = 0; i < sizeof ids / sizeof *ids; i++) {
        root_ring(PAGE, PAGE);
        memset(lite->task_root, 0, sizeof lite->task_root);
        uint32_t cmd[7] = {0x38, 28, 1, ids[i], 0, 0, 77};
        memcpy(words(P_FIFO + 1), cmd, sizeof cmd);
        wr32(GFX + 0x1008, sizeof cmd);
        for (uint32_t t = 0; t < 512; t++) CHECK(lite->task_root[t] == (t == ids[i] >> 1 ? 77u : 0u), "id %x: task %u has %u", ids[i], t, lite->task_root[t]);
    }

    /* The command's words from its id on lie in a page that gives another id at the second read. */
    root_ring(PAGE - 12, PAGE);
    memset(lite->task_root, 0, sizeof lite->task_root);
    uint32_t head[3] = {0x38, 28, 1};
    memcpy(mem + (size_t)(P_FIFO + 1) * PAGE - 12, head, sizeof head);
    changing_word[0] = 2 << 1, changing_word[1] = 3 << 1, other_word = 77, reads = 0;
    changing = mem + (size_t)(P_FIFO + 1) * PAGE;
    CHECK(!mprotect(changing, PAGE, PROT_NONE), "no page to change");
    wr32(GFX + 0x1008, 28);
    CHECK(!mprotect(changing, PAGE, PROT_READ | PROT_WRITE), "the page stays closed");
    changing = NULL;
    CHECK(reads == 1, "the id was read %u times", reads);
    CHECK(lite->task_root[2] == 77 && !lite->task_root[3], "tasks 2 and 3 have %u and %u", lite->task_root[2], lite->task_root[3]);
    memset(lite->task_root, 0, sizeof lite->task_root);
    puts("task ids: ok");
}

/* ---- channel rings ---- */

/* Channel ch's one-page ring, empty; returns its record: {write, read, -1, id, table page} */
static uint32_t *channel(uint32_t ch) {
    wr32(GFX + 0x1030, PAGE_NO(P_FIFO));
    wr32(GFX + 0x101c, PAGE_NO(P_ROOT));
    uint32_t *rec = words(P_ROOT) + (0x400 + 0x14 * (ch - 1)) / 4, all[5] = {0, 0, ~0u, ch, PAGE_NO(P_TABLES + ch)};
    memcpy(rec, all, sizeof all);
    memset(words(P_TABLES + ch), 0, PAGE);
    memset(words(P_RINGS + ch), 0, PAGE);
    words(P_TABLES + ch)[0] = PAGE_NO(P_RINGS + ch);
    lite->submitted[ch] = 0, lite->barrier_waits[ch] = 0, lite->chan_pending = 0;
    return rec;
}

static void test_channel_ring(void) {
    uint32_t *stamp = words(P_FIFO) + 1;
    for (int metal = 0; metal < 2; metal++) {
        use_metal(metal);
        uint32_t *rec = channel(1), *ring = words(P_RINGS + 1);
        for (uint32_t i = 0; i < PAGE / 16; i++) ring[4 * i] = 0x3f, ring[4 * i + 1] = 16, ring[4 * i + 2] = i + 1;
        rec[0] = PAGE;
        wr32(GFX + 0x1020, 1);
        CHECK(rec[1] == PAGE && lite->submitted[1] == PAGE / 16, "a full ring: read index %x, stamp %u", rec[1], lite->submitted[1]);
        CHECK(submits == (metal ? PAGE / 16 : 0), "%u commands handed over", submits);
        if (!metal) CHECK(*stamp == PAGE / 16, "stamp %u", *stamp);
        static const uint32_t wrong[] = {1, 15, 17, PAGE + 16, 0x80000000, 0xfffffff0};
        for (uint32_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
            rec[0] = wrong[i], rec[1] = 0, lite->submitted[1] = 0, submits = 0;
            wr32(GFX + 0x1020, 1);
            CHECK(rec[1] == wrong[i], "write index %x: read index %x", wrong[i], rec[1]);
            CHECK(lite->submitted[1] == (wrong[i] == 17 ? 1u : 0u), "write index %x: stamp %u", wrong[i], lite->submitted[1]);
        }
        rec[0] = 16, rec[1] = 0xfffffff0, lite->submitted[1] = 0;
        wr32(GFX + 0x1020, 1);
        CHECK(rec[1] == 16 && lite->submitted[1] == 1, "indices past 2^32: read index %x, stamp %u", rec[1], lite->submitted[1]);
    }
    puts("channel rings: ok");
}

/* Barriers come from the command they are in, not from what follows it. */
static void test_barriers(void) {
    use_metal(1);
    channel(2);
    uint32_t *rec = channel(1), *ring = words(P_RINGS + 1);
    uint32_t cmd[7] = {1u << 16 | 0x3f, 20, 5, 2, 9, 0, 0}; /* waits for stamp 9 of channel 2 */
    memcpy(ring, cmd, sizeof cmd);
    rec[0] = 20;
    wr32(GFX + 0x1020, 1);
    CHECK(!submits && !rec[1] && lite->chan_pending == 1u << 1, "a barrier was not waited for: %u commands, pending %x", submits, lite->chan_pending);
    lite->submitted[2] = 9;
    hv_pvg_lite_poll(lite);
    CHECK(submits == 1 && rec[1] == 20 && !lite->chan_pending, "%u commands after the barrier", submits);

    lite->submitted[2] = 0;
    uint32_t brief[7] = {2u << 16 | 0x3f, 12, 6, 2, 9, 2, 9};
    memcpy(ring, brief, sizeof brief);
    rec[0] = 12, rec[1] = 0;
    wr32(GFX + 0x1020, 1);
    CHECK(submits == 2 && rec[1] == 12 && !lite->chan_pending, "a command without room for barriers: %u commands, pending %x", submits, lite->chan_pending);
    puts("barriers: ok");
}

/* With enough waiting for the Metal side, commands stay in their ring until a poll finds room. */
static void test_channel_waits(void) {
    use_metal(1);
    uint32_t *rec = channel(1), *ring = words(P_RINGS + 1);
    for (uint32_t i = 0; i < 4; i++) ring[4 * i] = 0x3f, ring[4 * i + 1] = 16, ring[4 * i + 2] = i + 1;
    rec[0] = 64;
    queued = QUEUED_MOST;
    wr32(GFX + 0x1020, 1);
    CHECK(!submits && !rec[1] && lite->chan_pending == 1u << 1, "%u commands, read index %x, pending %x", submits, rec[1], lite->chan_pending);
    hv_pvg_lite_poll(lite);
    CHECK(!submits && lite->chan_pending == 1u << 1, "%u commands with no room yet", submits);
    queued = 0;
    hv_pvg_lite_poll(lite);
    CHECK(submits == 4 && rec[1] == 64 && !lite->chan_pending && lite->submitted[1] == 4, "%u commands, read index %x, pending %x", submits, rec[1], lite->chan_pending);
    puts("waiting channels: ok");
}

/* ---- the mapper ---- */

static void test_mapper(void) {
    use_metal(1);
    uint32_t *ring = words(P_MAPPER);
    for (uint32_t i = 0; i < 4; i++) ring[4 * i] = 2, ring[4 * i + 1] = 10 + i;
    wr64(IOSFC + 0x1000, PAGE_PA(P_MAPPER));
    wr64(IOSFC + 0x1008, 4);
    static const uint64_t wrong[] = {5, 1ull << 40, ~0ull};
    for (uint32_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        wr64(IOSFC + 0x1020, 0);
        wr64(IOSFC + 0x1018, wrong[i]);
        CHECK(rd64(IOSFC + 0x1020) == wrong[i] && !unmaps, "index %llx: %u unmaps", (unsigned long long)wrong[i], unmaps);
    }
    wr64(IOSFC + 0x1020, 0);
    wr64(IOSFC + 0x1008, ~0ull); /* longer than RAM */
    wr64(IOSFC + 0x1018, ~0ull);
    CHECK(rd64(IOSFC + 0x1020) == ~0ull && !unmaps, "%u unmaps from a ring longer than RAM", unmaps);

    wr64(IOSFC + 0x1008, 4);
    wr64(IOSFC + 0x1020, 0);
    wr64(IOSFC + 0x1018, 4);
    CHECK(rd64(IOSFC + 0x1020) == 4 && unmaps == 4 && unmapped == 13, "a full ring: %u unmaps, the last %u", unmaps, unmapped);
    wr64(IOSFC + 0x1018, 6);
    CHECK(rd64(IOSFC + 0x1020) == 6 && unmaps == 6 && unmapped == 11, "around the ring: %u unmaps, the last %u", unmaps, unmapped);

    queued = QUEUED_MOST + 1;
    wr64(IOSFC + 0x1018, 8);
    CHECK(rd64(IOSFC + 0x1020) == 6 && unmaps == 6, "%u unmaps with no room", unmaps);
    queued = 0;
    hv_pvg_lite_poll(lite);
    CHECK(rd64(IOSFC + 0x1020) == 8 && unmaps == 8 && unmapped == 13, "%u unmaps at the poll", unmaps);
    puts("mapper: ok");
}

/* ---- the count of commands (HV_PVG_TALLY) ---- */

static void test_tally(void) {
    use_metal(0);
    lite->tally = 1, lite->bad = 0;
    memset(words(P_TASK), 0, PAGE);
    memset(words(P_LAST), 0, PAGE);
    words(P_TASK)[0] = PAGE_NO(P_LAST), words(P_TASK)[1] = 1; /* one table, the last page of RAM */
    lite->task_root[1] = PAGE_NO(P_TASK);
    words(P_LAST)[0] = PAGE_NO(P_LAST); /* the only page mapped: the reads below fail, and what they looked at is reported */
    static const uint64_t offs[] = {4095ull << 14, 8191ull << 14, 1ull << 60 | 5ull << 14, 5ull << 14, 1ull << 14, 0 - 8ull};
    for (uint32_t i = 0; i < sizeof offs / sizeof *offs; i++) {
        uint32_t *rec = channel(3), *ring = words(P_RINGS + 3);
        uint32_t cmd[10] = {0x43, 40, i + 1, 1, 0, 1, (uint32_t)offs[i], (uint32_t)(offs[i] >> 32), 64, 0};
        memcpy(ring, cmd, sizeof cmd);
        rec[0] = 40;
        wr32(GFX + 0x1020, 3);
        CHECK(rec[1] == 40 && lite->submitted[3] == i + 1 && lite->bad == i + 1, "offset %llx: %llu bad", (unsigned long long)offs[i], (unsigned long long)lite->bad);
    }
    lite->tally = 0;
    puts("tally: ok");
}

int main(void) {
    alarm(120); /* a ring that never ends */
    for (int i = 0; i < 2; i++) {
        struct sigaction a = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO};
        CHECK(!sigaction(i ? SIGSEGV : SIGBUS, &a, NULL), "no signal handler");
    }
    uint8_t *all = mmap(NULL, (size_t)(PAGES + 2) * PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(all != MAP_FAILED && !mprotect(all + PAGE, (size_t)PAGES * PAGE, PROT_READ | PROT_WRITE), "no memory");
    mem = all + PAGE;
    CHECK(!hv_machine_init(&machine, 4 << 20) && !hv_machine_add_ram(&machine, RAM_PA, (uint64_t)PAGES * PAGE, mem, 0), "no machine");
    HvGic *gic = hv_gicv3_create(&machine, 0x10000000, 0x10010000);
    lite = hv_pvg_lite_create(&machine, gic, GFX, IOSFC, 32 + 0x11, 32 + 0x10);
    test_swaps();
    test_gamma_offsets();
    test_root_ring();
    test_task_ids();
    test_channel_ring();
    test_barriers();
    test_channel_waits();
    test_mapper();
    test_tally();
    hv_pvg_lite_destroy(lite);
    puts("graphics rings: ok");
    return 0;
}

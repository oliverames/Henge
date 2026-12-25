/* Sizes, offsets and record lengths the graphics replay reads from guest memory (devices/pvg_metal.m), at their limits and
   past them. The replay is built into this test with a small stand-in for the device below it (the hv_pvg_lite functions),
   so each call can be given its record directly, up against memory that cannot be read. No encoder reaches the GPU: calls
   get none, or one that notes what it was asked. Only the test of failures commits command buffers, with nothing in them. */
#include "../devices/pvg_metal.m"
#include "fuzz_pipelines.h"

#include <malloc/malloc.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(ok, ...)                                                                         \
    do {                                                                                       \
        if (!(ok)) {                                                                           \
            fprintf(stderr, "FAIL %s:%d: %s: ", __func__, __LINE__, #ok);                      \
            fprintf(stderr, __VA_ARGS__), fputc('\n', stderr);                                 \
            exit(1);                                                                           \
        }                                                                                      \
    } while (0)

/* ---- the guest: 16 MB, where task address, physical address and place in the array are the same ---- */

enum { PAGE = 0x4000, PAGES = 1024, P_LIST = 1, P_DESC = 2, P_PAGES = 3, P_RECORDS = 4, P_DATA = 300, P_PIXELS = 600, TASK = 1 };
static uint8_t *mem;
static uint32_t longest_read;
static int moving; /* the task's page P_DATA is another one each time it is looked up */
static uint32_t moves;

static uint8_t *at_page(uint32_t page) { return mem + (size_t)page * PAGE; }
static BOOL shares_pages; /* whether the device makes buffers over memory it is given: some virtual ones might not */
static BOOL in_mem(uint64_t at, uint64_t n) { return n <= (uint64_t)PAGES * PAGE && at <= (uint64_t)PAGES * PAGE - n; }

int hv_pvg_lite_task_read(HvPvgLite *p, uint32_t task, uint64_t at, void *to, uint32_t n) {
    longest_read = MAX(longest_read, n);
    if (task != TASK || !in_mem(at, n)) return -1;
    memcpy(to, mem + at, n);
    return 0;
}
void hv_pvg_lite_task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out) {
    for (uint64_t i = 0; i < n; i++) out[i] = first + i < PAGES ? (uint32_t)(first + i) : 0;
    if (moving && first == P_DATA) out[0] = P_DATA + ++moves % 200;
}
uint8_t *hv_pvg_lite_page(HvPvgLite *p, uint32_t page) { return page < PAGES ? at_page(page) : NULL; }
void *hv_pvg_lite_phys(HvPvgLite *p, uint64_t pa, uint64_t n) { return in_mem(pa, n) ? mem + pa : NULL; }
uint64_t hv_pvg_lite_task_objects(HvPvgLite *p, uint32_t task) { return P_LIST * PAGE; }
int hv_pvg_lite_old_driver(HvPvgLite *p) { return 0; }
const uint8_t *hv_pvg_lite_surface(HvPvgLite *p, uint32_t mapping) { return mapping < 16 ? at_page(P_DESC) + mapping * 0x400 : NULL; }
uint8_t *hv_pvg_lite_display_page(HvPvgLite *p) { return NULL; }
static unsigned commands_run;
void hv_pvg_lite_command(HvPvgLite *p, const uint32_t *command, uint32_t length) { commands_run++; }
static uint32_t stamps, last_stamp;
void hv_pvg_lite_complete(HvPvgLite *p, uint32_t channel, uint32_t stamp) { stamps++, last_stamp = stamp; }
int hv_pvg_trace_on(void) { return 0; }

/* n zeroed bytes that end where readable memory does */
static uint8_t *tail(uint32_t n) {
    static uint8_t *pages;
    if (!pages) {
        pages = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        CHECK(pages != MAP_FAILED && !mprotect(pages + PAGE, PAGE, PROT_NONE), "no guard page");
    }
    memset(pages, 0, PAGE);
    return pages + PAGE - n;
}

static void w16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void w32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void w64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

/* The older form of a texture description, 24 bytes: 2D, BGRA8, one level */
static void image(uint8_t *d, uint32_t w, uint32_t h) {
    d[0] = 2, d[1] = 1, w16(d + 2, 80), w32(d + 4, w), w32(d + 8, h), w32(d + 12, 1), w16(d + 16, 1), w16(d + 18, 1), w16(d + 20, 1), w16(d + 22, 0);
}

/* An entry of the object list */
static void list_entry(uint32_t ref, uint32_t type, uint32_t size, uint64_t at) {
    uint32_t e[3] = {type | size << 8, (uint32_t)at, (uint32_t)(at >> 32)};
    memcpy(at_page(P_LIST) + 12 * ref, e, 12);
}
/* An object made here, found by the replay under ref */
static HvObject *put_object(HvReplay *r, uint32_t ref, id object) {
    HvObject *o = [HvObject new];
    list_entry(ref, 1, 0, ref);
    memcpy(o->entry, at_page(P_LIST) + 12 * ref, 12);
    o->object = object;
    if (!r->tasks[@(TASK)]) r->tasks[@(TASK)] = [NSMutableDictionary new];
    r->tasks[@(TASK)][@(ref)] = o;
    return o;
}

/* ---- records ---- */

static void run_call(HvReplay *r, uint32_t tag, Rec rec) {
    r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = YES; /* draws and dispatches are read only then, and calls 116, 122 and 208 clear them */
    if (tag < 200) [r render:nil tag:tag rec:rec task:TASK];
    else if (tag < 300) [r compute:nil tag:tag rec:rec task:TASK];
    else if (tag < 400) [r blit:nil tag:tag rec:rec task:TASK];
    else [r info:tag rec:rec task:TASK];
}

/* Every call with a record cut short, and with a list longer than its record. A read past the end faults. */
static void test_short_records(HvReplay *r) {
    static const uint32_t sizes[] = {0, 4, 8, 12, 20, 28, 47, 80, 96}, ranges[][2] = {{0, 170}, {200, 220}, {300, 320}, {450, 470}};
    for (int k = 0; k < 4; k++)
        for (uint32_t tag = ranges[k][0]; tag < ranges[k][1]; tag++)
            for (uint32_t i = 0; i < sizeof sizes / sizeof *sizes; i++) run_call(r, tag, (Rec){tail(sizes[i]), sizes[i]});
    static const uint32_t lists[] = {27, 110, 112, 113, 114, 125, 127, 128, 129, 134, 135, 137, 157, 161, 165, 203, 204, 206};
    for (uint32_t i = 0; i < sizeof lists / sizeof *lists; i++) {
        uint8_t *p = tail(12); /* sixteen entries, or so it says: within every list's limit */
        w32(p, lists[i] == 27 || lists[i] == 134 || lists[i] == 135 || lists[i] == 137 ? 16 : 0), w32(p + 4, 16);
        run_call(r, lists[i], (Rec){p, 12});
    }
    r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = NO;
    puts("short records: ok");
}

static void test_short_pass(HvReplay *r) {
    static const uint32_t sizes[] = {0, 4, 0x28, 0x47, 0x48, 0x4c, 0x80};
    for (uint32_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        Rec rec = {tail(sizes[i]), sizes[i]};
        CHECK(![r beginPass:rec task:TASK commandBuffer:nil], "a pass from %u bytes", sizes[i]);
    }
    puts("short render passes: ok");
}

static void test_serialized(HvReplay *r) {
    uint64_t at = P_RECORDS * PAGE;
    uint8_t *p = mem + at;
    memset(p, 0, 256);
    w32(p, 3), w32(p + 4, 28), w64(p + 12, 0x180000000ull | 1u << 26), w32(p + 24, 0x42000000);
    static const uint32_t sampler[] = {0, 1, 4, 12, 16, 20, 27};
    for (uint32_t i = 0; i < sizeof sampler / sizeof *sampler; i++) CHECK(![r makeSerialized:at length:sampler[i] task:TASK], "a sampler from %u bytes", sampler[i]);
    CHECK([r makeSerialized:at length:28 task:TASK], "no sampler from a whole record");

    memset(p, 0, 256), w32(p, 4);
    CHECK(![r makeSerialized:at length:12 task:TASK], "depth state without flags");
    CHECK([r makeSerialized:at length:16 task:TASK], "no depth state from a whole record");
    w32(p + 12, 1 << 4);
    CHECK(![r makeSerialized:at length:16 task:TASK], "a front side that is not there");
    CHECK([r makeSerialized:at length:28 task:TASK], "no stencil state from a whole record");
    w32(p + 12, 1 << 5);
    CHECK(![r makeSerialized:at length:28 task:TASK], "a back side that is not there");
    CHECK([r makeSerialized:at length:40 task:TASK], "no stencil state from a whole record");
    puts("serialized objects: ok");
}

/* ---- objects ---- */

/* A 4x4 texture backed by guest page P_DATA, {length, page, levels, slices, base, stride, table, description}: 108 bytes */
static uint64_t texture_record(uint64_t length, uint16_t mips_told, uint16_t slices_told, uint64_t base, uint32_t w, uint32_t h) {
    uint8_t *p = at_page(P_RECORDS) + 0x400;
    memset(p, 0, 0x400);
    w64(p, length), w32(p + 8, P_DATA);
    w16(p + 12, mips_told), w16(p + 14, slices_told), w64(p + 16, base), w64(p + 24, 64);
    p[12 + 0x15] = 1;
    uint8_t *mip = p + 36;
    for (int i = 0; i < mips_told; i++, mip += 36) w64(mip + 0x10, 16), w32(mip + 0x18, w), w32(mip + 0x1c, h), w32(mip + 0x20, 1);
    w32(mip, 1), w32(mip + 4, 36), image(mip + 12, 4, 4);
    return P_RECORDS * PAGE + 0x400;
}

static void test_texture_record(HvReplay *r) {
    static const uint32_t cut[] = {0, 4, 12, 35, 36, 84, 107};
    uint64_t at = texture_record(PAGE, 1, 1, 0, 4, 4);
    for (uint32_t i = 0; i < sizeof cut / sizeof *cut; i++) {
        HvObject *o = [HvObject new];
        [r makeTexture:o at:at size:cut[i] task:TASK];
        CHECK(!o->object, "a texture from %u bytes", cut[i]);
    }
    HvObject *o = [HvObject new];
    [r makeTexture:o at:at size:108 task:TASK];
    CHECK(o->object, "no texture from a whole record");
    puts("texture records: ok");
}

static void test_object_lengths(HvReplay *r) {
    static const uint64_t lengths[] = {0, 1ull << 40, ~0ull, ~0ull - 0x3fff};
    uint8_t *p = at_page(P_RECORDS) + 0x200;
    for (int i = 0; i < 4; i++) {
        memset(p, 0, 32), w64(p, lengths[i]), w32(p + 8, P_DATA);
        HvObject *b = [HvObject new], *h = [HvObject new], *t = [HvObject new];
        [r makeBuffer:b at:(uint64_t)(p - mem) task:TASK];
        CHECK(!b->object && !b->mapped, "a buffer of %llu bytes", lengths[i]);
        w32(p, P_DATA), w64(p + 4, lengths[i]), p[12] = 0;
        [r makeHeap:h at:(uint64_t)(p - mem) task:TASK];
        CHECK(!h->object && !h->heap_whole, "a heap of %llu bytes", lengths[i]);
        t->length = lengths[i], t->vpage = P_DATA;
        CHECK(!map_pages(r, TASK, t) && !t->mapped, "%llu bytes mapped", lengths[i]);
        t->length = 0;
    }
    /* A function: {offset, length, tag, size} */
    memset(p, 0, 32), w64(p, P_DATA * PAGE), w32(p + 8, 0xfffffff0u), w32(p + 12, 0xf), w32(p + 16, 20);
    longest_read = 0;
    CHECK(![r makeFunction:(uint64_t)(p - mem) task:TASK], "a function of 4 GB");
    CHECK(longest_read <= 64u << 20, "%u bytes asked for one function", longest_read);

    memset(p, 0, 32), w64(p, PAGE + 1), w32(p + 8, P_DATA);
    HvObject *b = [HvObject new];
    [r makeBuffer:b at:(uint64_t)(p - mem) task:TASK];
    if (!shares_pages) puts("a buffer over guest pages: skipped, this device makes none");
    else CHECK(b->object && b->length == 2 * PAGE && [(id<MTLBuffer>)b->object length] == 2 * PAGE, "no two-page buffer");
    puts("object lengths: ok");
}

/* ---- answers in guest buffers ---- */

/* A buffer object whose one page of mapping has a page of ours on either side */
static HvObject *framed_buffer(HvReplay *r, uint32_t ref, uint8_t **region) {
    vm_address_t at = 0;
    CHECK(vm_allocate(mach_task_self(), &at, 3 * PAGE, VM_FLAGS_ANYWHERE) == KERN_SUCCESS, "no memory");
    HvObject *o = put_object(r, ref, [r->device newBufferWithLength:PAGE options:MTLResourceStorageModeShared]);
    o->mapped = (uint8_t *)at + PAGE, o->length = PAGE, o->vpage = P_DATA;
    o->pages = malloc(4), o->pages[0] = P_DATA;
    memset((void *)at, 0xaa, 3 * PAGE);
    *region = (uint8_t *)at;
    return o;
}
static BOOL untouched(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i] != 0xaa) return NO;
    return YES;
}

static void test_info_offsets(HvReplay *r) {
    enum { REF = 5 };
    uint8_t *region;
    HvObject *o = framed_buffer(r, REF, &region);
    CHECK(o->object, "no buffer");
    static const uint64_t past[] = {0 - 1ull, 0 - 4ull, 0 - 8ull, 0 - 16ull, 0 - 28ull, PAGE - 3, PAGE, 1ull << 63};
    for (uint32_t i = 0; i < sizeof past / sizeof *past; i++) {
        uint8_t *p = tail(16);
        w32(p, REF), w32(p + 4, REF), w64(p + 8, past[i]);
        [r info:461 rec:(Rec){p, 16} task:TASK];
        p = tail(20), w32(p, REF), w32(p + 8, REF), w64(p + 12, past[i]);
        [r info:460 rec:(Rec){p, 20} task:TASK];
        p = tail(0x2c), image(p, 4, 4), w32(p + 0x20, REF), w64(p + 0x24, past[i]);
        [r info:451 rec:(Rec){p, 0x2c} task:TASK];
        p = tail(12), w32(p, REF), w64(p + 4, past[i]);
        [r render:nil tag:164 rec:(Rec){p, 12} task:TASK];
        CHECK(untouched(region, 3 * PAGE), "a write at offset %llu", past[i]);
    }
    uint8_t *p = tail(16);
    w32(p, REF), w32(p + 4, REF), w64(p + 8, PAGE - 28);
    [r info:461 rec:(Rec){p, 16} task:TASK];
    uint64_t gpu;
    memcpy(&gpu, region + 2 * PAGE - 28, 8);
    CHECK(gpu == [(id<MTLBuffer>)o->object gpuAddress], "a buffer's address not told in the last 28 bytes");
    p = tail(0x2c), image(p, 4, 4), w16(p + 22, MTLResourceStorageModePrivate), w32(p + 0x20, REF);
    [r info:451 rec:(Rec){p, 0x2c} task:TASK];
    CHECK(!untouched(region + PAGE, 16) && untouched(region, PAGE) && untouched(region + 2 * PAGE, PAGE), "a texture's size in a heap not told");

    /* Calls of the other encoders are no questions */
    memset(region, 0xaa, 3 * PAGE);
    static const uint32_t others[] = {0, 110, 200, 301, 449};
    for (uint32_t i = 0; i < sizeof others / sizeof *others; i++) {
        p = tail(0x58), w32(p, REF), w32(p + 4, REF);
        [r info:others[i] rec:(Rec){p, 0x58} task:TASK];
        CHECK(untouched(region, 3 * PAGE), "call %u answered", others[i]);
    }

    /* A buffer that is not there, and sizes no texture has */
    static const uint32_t refs[] = {0, 77};
    for (int i = 0; i < 2; i++) {
        p = tail(0x2c), image(p, 4, 4), w32(p + 0x20, refs[i]);
        [r info:451 rec:(Rec){p, 0x2c} task:TASK];
        p = tail(0x34), w32(p + 0x28, refs[i]);
        [r info:469 rec:(Rec){p, 0x34} task:TASK];
    }
    static const uint32_t w[] = {0, 40000};
    for (int i = 0; i < 2; i++) {
        p = tail(0x2c), image(p, w[i], 4), w32(p + 0x20, REF), w64(p + 0x24, 64);
        [r info:451 rec:(Rec){p, 0x2c} task:TASK];
        CHECK(untouched(region + PAGE + 64, 16), "a size told for a texture %u wide", w[i]);
    }
    /* The colour probe's copy of the display's gamma table: read in the same way */
    const char *base, *matched;
    cp.g_len = 32, cp.g_off = 0 - 16ull;
    CHECK(!cp_gamma_ptr(o, &base, &matched), "a table at an offset whose end wraps");
    cp.g_off = PAGE - 32;
    CHECK(cp_gamma_ptr(o, &base, &matched) == region + 2 * PAGE - 32, "no table in the last 32 bytes");
    cp.g_len = cp.g_off = 0;

    [r->tasks removeAllObjects];
    vm_deallocate(mach_task_self(), (vm_address_t)region, PAGE);
    vm_deallocate(mach_task_self(), (vm_address_t)region + 2 * PAGE, PAGE);
    puts("info offsets: ok");
}

/* An answer goes to the mapping the buffer has when it is written, though finding the texture asked about, which lies on
   that buffer, gives the buffer a new one. */
static void test_info_mapping(HvReplay *r) {
    enum { BUFFER = 10, TEXTURE = 11 };
    uint8_t *p = at_page(P_RECORDS) + 0x200;
    memset(p, 0, 256);
    w64(p, PAGE), w32(p + 8, P_DATA);
    list_entry(BUFFER, OBJ_BUFFER, 16, (uint64_t)(p - mem));
    uint8_t *t = p + 64;
    w32(t, 9), w32(t + 4, 56), w32(t + 8, TEXTURE), w32(t + 12, BUFFER), w64(t + 24, 256), image(t + 32, 16, 16);
    list_entry(TEXTURE, OBJ_LINEAR_TEXTURE, 56, (uint64_t)(t - mem));
    HvObject *view = [r object:TEXTURE task:TASK];
    if (!view->object) {
        puts("info mapping: skipped, this device has no textures on buffers");
        [r->tasks removeAllObjects];
        return;
    }
    memset(at_page(P_DATA), 0xaa, 200 * PAGE);
    moving = 1;
    uint8_t *q = tail(16);
    w32(q, TEXTURE), w32(q + 4, BUFFER), w64(q + 8, 512);
    [r info:462 rec:(Rec){q, 16} task:TASK];
    moving = 0;
    HvObject *b = r->tasks[@(TASK)][@(BUFFER)];
    CHECK(moves >= 2 && b->mapped && !untouched(b->mapped + 512, 16), "the answer is not in the buffer (%u moves)", moves);
    [r->tasks removeAllObjects];
    puts("info mapping: ok");
}

/* ---- copies ---- */

/* An encoder that only notes what is asked of it, and whether that is within the buffer and the texture */
@interface NotedBlits : NSObject {
@public
    unsigned count, outside;
}
@end
@implementation NotedBlits
- (void)buffer:(id<MTLBuffer>)b at:(NSUInteger)off row:(NSUInteger)row image:(NSUInteger)image texture:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)m origin:(MTLOrigin)o size:(MTLSize)z {
    count++;
    unsigned __int128 end = (unsigned __int128)off + (unsigned __int128)row * (z.height ? z.height - 1 : 0) + (unsigned __int128)z.width * 4;
    if (end > b.length || s >= t.arrayLength || m >= t.mipmapLevelCount || o.x > t.width || z.width > t.width - o.x || o.y > t.height || z.height > t.height - o.y ||
        z.depth != 1 || o.z) outside++;
}
- (void)copyFromBuffer:(id<MTLBuffer>)b sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)z
             toTexture:(id<MTLTexture>)t destinationSlice:(NSUInteger)s destinationLevel:(NSUInteger)m destinationOrigin:(MTLOrigin)o {
    [self buffer:b at:off row:row image:image texture:t slice:s level:m origin:o size:z];
}
- (void)copyFromBuffer:(id<MTLBuffer>)b sourceOffset:(NSUInteger)off sourceBytesPerRow:(NSUInteger)row sourceBytesPerImage:(NSUInteger)image sourceSize:(MTLSize)z
             toTexture:(id<MTLTexture>)t destinationSlice:(NSUInteger)s destinationLevel:(NSUInteger)m destinationOrigin:(MTLOrigin)o options:(MTLBlitOption)options {
    [self buffer:b at:off row:row image:image texture:t slice:s level:m origin:o size:z];
}
- (void)copyFromTexture:(id<MTLTexture>)t sourceSlice:(NSUInteger)s sourceLevel:(NSUInteger)m sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)z toBuffer:(id<MTLBuffer>)b
      destinationOffset:(NSUInteger)off destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image {
    [self buffer:b at:off row:row image:image texture:t slice:s level:m origin:o size:z];
}
- (void)copyFromTexture:(id<MTLTexture>)t sourceSlice:(NSUInteger)s sourceLevel:(NSUInteger)m sourceOrigin:(MTLOrigin)o sourceSize:(MTLSize)z toBuffer:(id<MTLBuffer>)b
      destinationOffset:(NSUInteger)off destinationBytesPerRow:(NSUInteger)row destinationBytesPerImage:(NSUInteger)image options:(MTLBlitOption)options {
    [self buffer:b at:off row:row image:image texture:t slice:s level:m origin:o size:z];
}
- (void)copyFromBuffer:(id<MTLBuffer>)a sourceOffset:(NSUInteger)from toBuffer:(id<MTLBuffer>)b destinationOffset:(NSUInteger)to size:(NSUInteger)n {
    count++;
    if (n > a.length || from > a.length - n || n > b.length || to > b.length - n) outside++;
}
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)range value:(uint8_t)value {
    count++;
    if (range.length > b.length || range.location > b.length - range.length) outside++;
}
@end

static void page_texture(HvReplay *r, uint16_t mips, uint16_t slices, uint64_t base, uint32_t w, uint32_t h, unsigned copies) {
    HvObject *o = [HvObject new];
    [r makeTexture:o at:texture_record(PAGE, mips, slices, base, w, h) size:72 + 36u * mips task:TASK];
    CHECK(o->object, "no texture");
    for (int down = 0; down < 2; down++) {
        NotedBlits *notes = [NotedBlits new];
        id<MTLBlitCommandEncoder> e = (id)notes;
        [r page:o toGuest:down task:TASK blit:&e commandBuffer:nil];
        CHECK(!notes->outside && notes->count == copies, "%u copies, %u outside, for %u levels, %u slices, %ux%u at %llu", notes->count, notes->outside, mips, slices, w, h, base);
    }
}

static void test_paging(HvReplay *r) {
    if (!shares_pages) { puts("texture paging: skipped, this device makes no buffer over guest pages"); return; }
    page_texture(r, 1, 1, 0, 4, 4, 1);
    page_texture(r, 1, 1, PAGE - 64, 4, 4, 1);  /* the last bytes of the page */
    page_texture(r, 1, 1, PAGE - 63, 4, 4, 0);
    page_texture(r, 1, 1, 0 - 32ull, 4, 4, 0);  /* the end wraps to 32 */
    page_texture(r, 1, 1, 0 - 64ull, 4, 4, 0);
    page_texture(r, 1, 5, 0, 4, 4, 1);          /* more slices and levels than the texture has */
    page_texture(r, 3, 1, 0, 4, 4, 1);
    page_texture(r, 1, 1, 0, 4, 8, 1);          /* a larger level: as much as the texture has */
    page_texture(r, 1, 1, 0, 4, 0xffffffff, 0);
    page_texture(r, 1, 1, 0, 0, 4, 0);
    puts("texture paging: ok");
}

static void test_copies(HvReplay *r) {
    enum { BUFFER = 20, TEXTURE = 21 };
    put_object(r, BUFFER, [r->device newBufferWithLength:4096 options:MTLResourceStorageModeShared]);
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:4 height:4 mipmapped:NO];
    put_object(r, TEXTURE, [r->device newTextureWithDescriptor:t]);
    /* Between buffers, and a fill: offset and length */
    static const struct { uint64_t off, n; unsigned ok; } spans[] = {{0, 4096, 1}, {4092, 4, 1}, {4096, 4, 0}, {0, 4100, 0}, {0 - 16ull, 32, 0}, {16, ~0ull - 8, 0}};
    for (uint32_t i = 0; i < sizeof spans / sizeof *spans; i++) {
        NotedBlits *notes = [NotedBlits new];
        for (int way = 0; way < 2; way++) {
            uint8_t *p = tail(0x20);
            w32(p, BUFFER), w32(p + 4, BUFFER), w64(p + 8 + 8 * way, spans[i].off), w64(p + 0x18, spans[i].n);
            [r blit:(id)notes tag:301 rec:(Rec){p, 0x20} task:TASK];
        }
        uint8_t *p = tail(21);
        w32(p, BUFFER), w64(p + 4, spans[i].off), w64(p + 12, spans[i].n);
        [r blit:(id)notes tag:306 rec:(Rec){p, 21} task:TASK];
        CHECK(!notes->outside && notes->count == 3 * spans[i].ok, "%u of 3 copies, %u outside: %llu bytes at %llu", notes->count, notes->outside, spans[i].n, spans[i].off);
    }
    /* Between the buffer and the texture: offset in the buffer, row, x, width, height, level */
    static const struct { uint64_t off, row, x, w, h; uint16_t level; unsigned ok; } areas[] = {
        {0, 256, 0, 4, 4, 0, 1}, {4096 - 3 * 256 - 16, 256, 0, 4, 4, 0, 1}, {4096 - 3 * 256, 256, 0, 4, 4, 0, 0}, {0 - 256ull, 256, 0, 4, 4, 0, 0},
        {0, 1ull << 63, 0, 4, 3, 0, 0}, {0, 256, 2, 4, 4, 0, 0}, {0, 256, ~0ull, 4, 4, 0, 0}, {0, 256, 0, 4, 5, 0, 0}, {0, 256, 0, 4, 4, 1, 0}};
    for (uint32_t i = 0; i < sizeof areas / sizeof *areas; i++) {
        NotedBlits *notes = [NotedBlits new];
        uint8_t *p = tail(0x56);
        w32(p, BUFFER), w32(p + 4, TEXTURE), w64(p + 8, areas[i].off), w64(p + 0x10, areas[i].row);
        w64(p + 0x20, areas[i].w), w64(p + 0x28, areas[i].h), w64(p + 0x30, 1), w64(p + 0x38, areas[i].x), w16(p + 0x52, areas[i].level);
        [r blit:(id)notes tag:300 rec:(Rec){p, 0x56} task:TASK];
        p = tail(0x56);
        w32(p, TEXTURE), w32(p + 4, BUFFER), w64(p + 8, areas[i].x), w64(p + 0x20, areas[i].w), w64(p + 0x28, areas[i].h), w64(p + 0x30, 1);
        w64(p + 0x38, areas[i].off), w64(p + 0x40, areas[i].row), w16(p + 0x52, areas[i].level);
        [r blit:(id)notes tag:302 rec:(Rec){p, 0x56} task:TASK];
        CHECK(!notes->outside && notes->count == 2 * areas[i].ok, "area %u: %u of 2 copies, %u outside", i, notes->count, notes->outside);
    }
    /* A depth texture has a row of bytes for each of its rows as well: offset, row, height */
    t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:4 height:4 mipmapped:NO];
    t.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depth = [r->device newTextureWithDescriptor:t];
    CHECK(depth, "no depth texture");
    put_object(r, TEXTURE, depth);
    static const struct { uint64_t off, row, h; unsigned ok; } depths[] = {
        {0, 256, 4, 1}, {4096 - 3 * 256 - 16, 256, 4, 1}, {4096, 1 << 20, 4, 0}, {4096, 256, 1, 0}, {4096 - 3 * 256, 256, 4, 0}, {0, 1 << 20, 4, 0}, {0, 256, 5, 0}};
    for (uint32_t i = 0; i < sizeof depths / sizeof *depths; i++) {
        NotedBlits *notes = [NotedBlits new];
        uint8_t *p = tail(0x56);
        w32(p, BUFFER), w32(p + 4, TEXTURE), w64(p + 8, depths[i].off), w64(p + 0x10, depths[i].row);
        w64(p + 0x20, 4), w64(p + 0x28, depths[i].h), w64(p + 0x30, 1);
        [r blit:(id)notes tag:300 rec:(Rec){p, 0x56} task:TASK];
        p = tail(0x56);
        w32(p, TEXTURE), w32(p + 4, BUFFER), w64(p + 0x20, 4), w64(p + 0x28, depths[i].h), w64(p + 0x30, 1);
        w64(p + 0x38, depths[i].off), w64(p + 0x40, depths[i].row);
        [r blit:(id)notes tag:302 rec:(Rec){p, 0x56} task:TASK];
        CHECK(!notes->outside && notes->count == 2 * depths[i].ok, "depth copy %u: %u of 2 copies, %u outside", i, notes->count, notes->outside);
    }
    /* Blocks, without a texture, which not every device makes: format, offset, row, side */
    id<MTLBuffer> b = [r->device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    static const struct { MTLPixelFormat format; uint64_t off, row, side; BOOL ok; } blocks[] = {
        {MTLPixelFormatBC1_RGBA, 2048, 128, 64, YES}, {MTLPixelFormatASTC_12x12_LDR, 4096 - 400, 80, 60, YES}, {MTLPixelFormatASTC_12x12_LDR, 4080, 16, 1, YES},
        {MTLPixelFormatBC1_RGBA, 4096, 128, 64, NO}, {MTLPixelFormatASTC_12x12_LDR, 4096, 16, 12, NO}, {MTLPixelFormatASTC_12x12_LDR, 0, 4096, 24, NO},
        {MTLPixelFormatASTC_12x12_LDR, 0, 1ull << 63, 36, NO}, {MTLPixelFormatBC1_RGBA, 0, 128, 0, NO}, {MTLPixelFormatBC1_RGBA, 0, 128, ~0ull, NO}};
    for (uint32_t i = 0; i < sizeof blocks / sizeof *blocks; i++)
        CHECK(copy_fits(b, blocks[i].off, blocks[i].row, 0, MTLSizeMake(blocks[i].side, blocks[i].side, 1), blocks[i].format) == blocks[i].ok, "copy of blocks %u", i);
    [r->tasks removeAllObjects];
    puts("copies: ok");
}

/* ---- surfaces ---- */

/* A one-plane surface's description, every one of its pages the guest page P_PIXELS */
static void describe(uint32_t mapping, uint64_t alloc, uint32_t first, uint64_t w, uint64_t h, uint64_t row, uint32_t fourcc) {
    uint8_t *d = at_page(P_DESC) + mapping * 0x400;
    memset(d, 0, 0x400);
    w32(d, P_PAGES << 2 | 1), w32(d + 4, fourcc), w64(d + 0x18, alloc), w64(d + 0x20, w), w64(d + 0x28, h), w64(d + 0x30, row), w32(d + 0x60, first);
    d[0x3e] = 1;
    for (uint32_t i = 0; i < PAGE / 4; i++) w32(at_page(P_PAGES) + 4 * i, P_PIXELS << 2 | 1);
}

/* Shows a surface now, whenever the last one was shown */
static void show(HvReplay *r, uint32_t mapping) {
    r->last_capture = 0;
    [r present:mapping];
}

static void test_surface_sizes(HvReplay *r) {
    HvPvgMetal *m = (__bridge HvPvgMetal *)r;
    const uint8_t *pixels;
    uint32_t w, h;
    /* The allocation and what is before it in its first page: their sum, and its rounding to pages, can wrap */
    static const struct { uint64_t alloc; uint32_t first; } wraps[] = {{0 - 0x4000ull, 0x8000}, {~0ull, 1}, {~0ull - 0x100, 0}, {1ull << 40, 0}, {0, 0}};
    for (uint32_t i = 0; i < sizeof wraps / sizeof *wraps; i++) {
        describe(0, wraps[i].alloc, wraps[i].first, 64, 64, 256, 'BGRA');
        CHECK(![r newSurface:0], "a surface of %llu bytes from %u on", wraps[i].alloc, wraps[i].first);
    }
    /* One page, with pictures that need more */
    static const struct { uint64_t w, h, row; uint32_t first, fourcc; } large[] = {
        {4096, 4096, 16384, 0, 'BGRA'}, {1920, 1080, 0x100000, 0, 'BGRA'}, {0x80000000, 0x80000000, 1ull << 33, 0, 'BGRA'}, {64, 65, 256, 0, 'BGRA'},
        {64, 64, 256, 4, 'BGRA'}, {64, 64, 256, 0, 'RGhA'}, {64, 3, 1ull << 63, 0, 'BGRA'}, {0, 64, 256, 0, 'BGRA'}, {64, 0, 256, 0, 'BGRA'}};
    for (uint32_t i = 0; i < sizeof large / sizeof *large; i++) {
        describe(1 + i, PAGE - large[i].first, large[i].first, large[i].w, large[i].h, large[i].row, large[i].fourcc);
        show(r, 1 + i);
        CHECK(hv_pvg_metal_frame(m, &pixels, &w, &h) == -1, "surface %u shown as %ux%u", i, w, h);
    }
    memset(at_page(P_PIXELS), 0x5c, PAGE);
    at_page(P_PIXELS)[PAGE - 1] = 0x77;
    describe(12, PAGE, 0, 64, 64, 256, 'BGRA');
    show(r, 12);
    CHECK(!hv_pvg_metal_frame(m, &pixels, &w, &h) && w == 64 && h == 64, "a picture that fills its page is not shown");
    CHECK(!memcmp(pixels, at_page(P_PIXELS), PAGE), "other pixels shown");
    /* Planes: where one starts, and that it is nowhere when it is not all within the surface */
    static const struct { uint64_t from, row, h; BOOL ok; } planes[] = {
        {0, 256, 64, YES}, {PAGE - 256, 256, 1, YES}, {PAGE - 256, 256, 2, NO}, {PAGE + 1, 256, 1, NO}, {~0ull - 255, 256, 1, NO}, {1ull << 63, 256, 1, NO}, {0, 256, 1ull << 56, NO}};
    HvObject *s = [HvObject new];
    s->mapped = at_page(P_PIXELS), s->alloc = PAGE, s->plane_count = 1;
    for (uint32_t i = 0; i < sizeof planes / sizeof *planes; i++) {
        s->plane_from[0] = planes[i].from, s->plane_row[0] = planes[i].row, s->plane_h[0] = planes[i].h;
        CHECK(plane_at(s, 0) == (planes[i].ok ? at_page(P_PIXELS) + planes[i].from : NULL), "plane %u", i);
    }
    s->mapped = NULL;
    [r->surfaces removeAllObjects];
    puts("surface sizes: ok");
}

/* ---- other GPUs ---- */

/* This machine's device, but of the Apple family given. What it is asked by name it answers itself where told to, does not
   know where told so, and leaves the rest to the real one. Metal's own checks ask it as they do any device. */
@interface OtherGPU : NSObject {
@public
    id<MTLDevice> real;
    NSInteger family;
    NSDictionary<NSString *, NSNumber *> *says;
    NSArray<NSString *> *unknown; /* the start of each name */
}
@end
@implementation OtherGPU
- (BOOL)supportsFamily:(MTLGPUFamily)f { return f > 1000 && f < 2000 ? f <= 1000 + family : [real supportsFamily:f]; }
- (BOOL)respondsToSelector:(SEL)sel {
    for (NSString *name in unknown)
        if ([NSStringFromSelector(sel) hasPrefix:name]) return NO;
    return says[NSStringFromSelector(sel)] || [super respondsToSelector:sel] || [real respondsToSelector:sel];
}
- (BOOL)conformsToProtocol:(Protocol *)p { return [real conformsToProtocol:p]; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    return [(NSObject *)real methodSignatureForSelector:sel] ?: (says[NSStringFromSelector(sel)] ? [NSMethodSignature signatureWithObjCTypes:"Q@:"] : nil);
}
- (void)forwardInvocation:(NSInvocation *)call {
    NSNumber *answer = says[NSStringFromSelector(call.selector)];
    if (!answer) { [call invokeWithTarget:real]; return; }
    uint64_t value = answer.unsignedLongLongValue;
    [call setReturnValue:&value];
}
@end
static OtherGPU *other_gpu(HvReplay *r, NSInteger family, NSDictionary *says, NSArray *unknown) {
    OtherGPU *d = [OtherGPU new];
    d->real = r->device, d->family = family, d->says = says, d->unknown = unknown;
    return d;
}
static FormatInfoFor format_info(void) { return (FormatInfoFor)dlsym(RTLD_DEFAULT, "MTLPixelFormatGetInfoForDevice"); }

/* The largest side goes by the texture's type and the GPU's family, whatever its height, where the GPU does not tell it */
static void test_texture_sides(HvReplay *r) {
    static const struct { MTLTextureType type; NSUInteger w, h, family; } sides[] = { /* the first family with this size, 0 for none */
        {MTLTextureType2D, 8192, 1, 2}, {MTLTextureType2D, 8193, 1, 3}, {MTLTextureType2D, 16384, 1, 3}, {MTLTextureType2D, 16385, 1, 10}, {MTLTextureType2D, 32768, 2, 10},
        {MTLTextureType2D, 1, 32768, 10}, {MTLTextureType2D, 32769, 1, 0}, {MTLTextureTypeCube, 8193, 8193, 3}, {MTLTextureTypeCube, 32768, 32768, 10}, {MTLTextureType1D, 16384, 1, 3},
        {MTLTextureType1D, 16385, 1, 10}, {MTLTextureType3D, 2048, 1, 2}, {MTLTextureType3D, 2049, 1, 0}, {MTLTextureTypeTextureBuffer, 1 << 26, 1, 2}, {MTLTextureTypeTextureBuffer, 1 << 28, 1, 3},
        {MTLTextureTypeTextureBuffer, (1 << 28) + 1, 1, 0}};
    for (NSUInteger family = 2; family <= 11; family++) {
        const Gpu *quiet = gpu_of((id)other_gpu(r, (NSInteger)family, nil, @[@"max"]));
        CHECK(quiet->family == family && quiet->group_threads == (family < 4 ? 512 : 1024) && quiet->textures == (family < 4 ? 31 : family < 6 ? 96 : 128), "limits of Apple%lu", (unsigned long)family);
        for (uint32_t i = 0; i < sizeof sides / sizeof *sides; i++) {
            MTLTextureDescriptor *t = [MTLTextureDescriptor new];
            t.textureType = sides[i].type, t.width = sides[i].w, t.height = sides[i].h;
            CHECK(texture_size_ok(quiet, t) == (sides[i].family && family >= sides[i].family), "type %lu of %lux%lu on Apple%lu", (unsigned long)sides[i].type, (unsigned long)sides[i].w,
                  (unsigned long)sides[i].h, (unsigned long)family);
        }
    }
    /* One that tells is believed */
    const Gpu *small = gpu_of((id)other_gpu(r, 9, @{@"maxTextureWidth1D": @100, @"maxTextureWidth2D": @300, @"maxTextureHeight2D": @200, @"maxTextureDimensionCube": @50, @"maxTextureLayers": @12,
                                                    @"maxFragmentTextures": @40, @"maxTotalComputeThreadsPerThreadgroup": @64}, nil));
    CHECK(small->side_1d == 100 && small->side_2d == 200 && small->side_cube == 50 && small->layers == 12 && small->textures == 40 && small->group_threads == 64, "a GPU's own limits not taken");
    CHECK(textures_that_fit(small, 0, 40) == 40 && textures_that_fit(small, 30, 40) == 10 && !textures_that_fit(small, 40, 1) && !textures_that_fit(small, 127, 1), "textures past the table");
    CHECK(group_ok(small, MTLSizeMake(8, 8, 1)) && !group_ok(small, MTLSizeMake(8, 8, 2)) && !group_ok(small, MTLSizeMake(65, 1, 1)) && !group_ok(small, MTLSizeMake(0, 1, 1)), "threads past the GPU's");
    puts("texture sides: ok");
}

/* What Metal says, but for a GPU without the 4:2:2 formats */
static FormatInfo lacks_422(id device, NSUInteger format) {
    FormatInfo i = format_info()(device, format);
    if (is_422((MTLPixelFormat)format)) i.flags = 0;
    return i;
}

/* The formats of each family are the ones Metal says it has, and are found without Metal's function too */
static void test_formats(HvReplay *r) {
    FormatInfoFor info = format_info();
    if (!info) puts("formats: this Metal does not tell them; only by family");
    const uint16_t bits = FORMAT_HERE | FORMAT_COLOR | FORMAT_DEPTH | FORMAT_STENCIL | FORMAT_SAMPLES;
    /* The tables are those of Apple's own GPUs; the one of a virtual Mac can have fewer formats than its family */
    BOOL real = ![r->device.name containsString:@"Paravirtual"];
    unsigned more = 0;
    for (NSInteger family = 0; family <= 12; family++) @autoreleasepool {
        id<MTLDevice> d = family == 12 ? r->device : (id)other_gpu(r, family, nil, nil);
        const Gpu *gpu = gpu_of(d), *tables = gpu_found(d, NULL);
        CHECK(gpu == gpu_of(d), "a device asked twice");
        for (uint32_t f = 0; f < FORMATS; f++) {
            uint16_t has = info && format_known(f) ? info(d, f).flags & bits : 0;
            if (!(has & FORMAT_HERE) || (f >= MTLPixelFormatBC1_RGBA && f <= MTLPixelFormatBC7_RGBAUnorm_sRGB && !d.supportsBCTextureCompression)) has = 0;
            if (info) CHECK(gpu->format[f] == has, "format %u on Apple%ld is %#x, not %#x", f, (long)family, gpu->format[f], has);
            if (info && !real) more += family == 12 && (tables->format[f] & ~has);
            else if (info) CHECK(!(tables->format[f] & ~has), "format %u of the tables for Apple%ld is %#x, not %#x", f, (long)family, tables->format[f], has);
            uint8_t record[24] = {2, 1};
            w16(record + 2, (uint16_t)f), w32(record + 4, 16), w32(record + 8, 16), w32(record + 12, 1), w16(record + 16, 1), w16(record + 18, 1), w16(record + 20, 1);
            BOOL ok = texture_ok(d, descriptor_v1(d, record));
            CHECK(!ok || (gpu->format[f] & FORMAT_HERE), "a texture of format %u on Apple%ld", f, (long)family);
            CHECK(ok || !(gpu->format[f] & FORMAT_HERE), "no texture of format %u on Apple%ld", f, (long)family);
        }
        for (uint32_t f = FORMATS; f <= 0xffff; f += 97) CHECK(!format_is(gpu, f, FORMAT_HERE), "format %u", f);
    }
    /* The tables by themselves: how many formats each family has, can draw into and takes samples of, without the BC ones */
    static const struct { uint32_t here, color, samples; } counts[] = {{150, 57, 70}, {167, 87, 75}, {168, 88, 75}, {172, 92, 75}, {215, 116, 75}, {224, 143, 79}, {227, 146, 79}, {227, 146, 79}};
    for (uint32_t i = 0; i < sizeof counts / sizeof *counts; i++) {
        Gpu *gpu = gpu_found((id)other_gpu(r, 2 + (NSInteger)i, @{@"supportsBCTextureCompression": @NO}, nil), NULL);
        uint32_t here = 0, color = 0, samples = 0;
        for (uint32_t f = 0; f < FORMATS; f++) here += format_is(gpu, f, FORMAT_HERE), color += format_is(gpu, f, FORMAT_COLOR), samples += format_is(gpu, f, FORMAT_SAMPLES);
        CHECK(here == counts[i].here && color == counts[i].color && samples == counts[i].samples, "the tables for Apple%u have %u formats, %u to draw into and %u with samples", 2 + i, here, color, samples);
    }
    /* What macOS draws with is on every GPU it can be drawn on */
    static const uint16_t plain[] = {1, 10, 13, 20, 23, 25, 30, 53, 55, 60, 65, 70, 71, 73, 80, 81, 90, 92, 94, 103, 105, 110, 112, 115, 123, 125, 252, 253, 260};
    for (uint32_t i = 0; i < sizeof plain / sizeof *plain; i++)
        CHECK(format_is(gpu_of(r->device), plain[i], FORMAT_HERE) && format_is(gpu_found(r->device, NULL), plain[i], FORMAT_HERE), "format %u not on this GPU", plain[i]);
    /* A format that every other GPU has can be missing: what Metal says still counts, and no table takes its place */
    if (info) {
        Gpu *gpu = gpu_found(r->device, lacks_422);
        CHECK(!gpu->format[MTLPixelFormatGBGR422] && !gpu->format[MTLPixelFormatBGRG422] && format_is(gpu, MTLPixelFormatBGRA8Unorm, FORMAT_HERE | FORMAT_COLOR), "a format the GPU has not");
        gpu = gpu_found((id)other_gpu(r, 9, @{@"supportsBCTextureCompression": @NO}, nil), info);
        CHECK(!gpu->format[MTLPixelFormatBC1_RGBA] && !gpu->format[MTLPixelFormatBC7_RGBAUnorm_sRGB], "BC formats without BC compression");
    }
    const Gpu *here = gpu_of(r->device);
    printf("formats: ok, %s is of family Apple%lu, textures of %lu, %u formats only in the tables\n", r->device.name.UTF8String, (unsigned long)here->family, (unsigned long)here->side_2d, more);
}

/* Every description taken for a GPU is one Metal's own check takes for it. It ends the process on any other, and says which. */
static void test_other_gpus(HvReplay *r) {
    if (![[MTLTextureDescriptor new] respondsToSelector:sel_registerName("validateWithDevice:")]) { puts("other GPUs: skipped, this Metal has no check to compare with"); return; }
    NSDictionary *none = @{@"supportsTexture2DMultisampleArray": @NO, @"supportsNonPrivateMSAATextures": @NO, @"supportsNonPrivateDepthStencilTextures": @NO,
                           @"supportsMemorylessRenderTargets": @NO, @"supportsAtomicUlongVoidMinMax": @NO, @"supportsBCTextureCompression": @NO, @"isMsaa32bSupported": @NO};
    static const struct { uint32_t usage; uint8_t storage, swizzle; } uses[] = {{1, 2, 0}, {5, 2, 0}, {1, 2, 1}, {4, 3, 0}, {3, 0, 0}, {0x21, 2, 0}, {17, 0, 1}};
    static const struct { uint32_t w, h, d, layers; } sizes[] = {{16, 16, 1, 1}, {16, 1, 1, 1}, {16, 16, 4, 1}, {16, 16, 1, 6}, {8192, 8192, 1, 1}, {16384, 1, 1, 2048}, {32768, 32768, 1, 1}, {2048, 2, 2048, 1}};
    unsigned taken = 0, refused = 0;
    for (NSInteger family = 2; family <= 12; family++)
        for (int bare = 0; bare < 2; bare++) {
            if (family == 12 && bare) continue;
            id<MTLDevice> d = family == 12 ? r->device : (id)other_gpu(r, family, bare ? none : nil, nil);
            for (uint32_t f = 1; f < FORMATS; f++) @autoreleasepool {
                if (!format_known(f)) continue;
                for (uint32_t k = 0; k < 10 * 4 * (sizeof uses / sizeof *uses) * (sizeof sizes / sizeof *sizes); k++) {
                    uint32_t type = k % 10, samples = 1u << k / 10 % 4, use = k / 40 % (sizeof uses / sizeof *uses), size = k / 40 / (sizeof uses / sizeof *uses);
                    if ((type == 4 || type == 8) != (samples > 1)) continue;
                    uint8_t record[0x27] = {(uint8_t)type, (uint8_t)f, (uint8_t)(f >> 8)};
                    uint32_t usage = uses[use].usage, w = sizes[size].w, h = sizes[size].h, depth = sizes[size].d;
                    uint16_t rest[4] = {1, (uint16_t)samples, (uint16_t)sizes[size].layers, (uint16_t)(uses[use].storage << 4)};
                    memcpy(record + 3, &usage, 4), memcpy(record + 7, &w, 4), memcpy(record + 11, &h, 4), memcpy(record + 15, &depth, 4), memcpy(record + 19, rest, 8);
                    memcpy(record + 0x23, uses[use].swizzle ? (uint8_t[]){5, 4, 3, 2} : (uint8_t[]){2, 3, 4, 5}, 4);
                    MTLTextureDescriptor *t = descriptor_v2(d, record);
                    if (!texture_ok(d, t)) { refused++; continue; }
                    ((void (*)(id, SEL, id))objc_msgSend)(t, sel_registerName("validateWithDevice:"), d);
                    taken++;
                }
            }
        }
    CHECK(taken > 10000 && refused > 10000, "%u taken, %u refused", taken, refused);
    printf("other GPUs: ok, %u descriptions taken, %u refused\n", taken, refused);
}

/* A texture as one of another GPU's, and of another format */
@interface OtherTexture : NSObject {
@public
    id real, device;
    MTLPixelFormat format;
}
@end
@implementation OtherTexture
- (id)device { return device; }
- (MTLPixelFormat)pixelFormat { return format; }
- (id)forwardingTargetForSelector:(SEL)sel { return real; }
@end

/* What goes by the GPU besides a texture's own format: the order of its channels, its rows on a buffer, and its views */
static void test_other_uses(HvReplay *r) {
    for (NSInteger family = 2; family <= 4; family++) {
        id<MTLDevice> d = (id)other_gpu(r, family, nil, nil);
        for (uint32_t usage = 1; usage <= 5; usage += 4) { /* to be read, and to be drawn into too */
            uint8_t record[0x27] = {2, 80};
            uint16_t rest[4] = {1, 1, 1, 2 << 4};
            w32(record + 3, usage), w32(record + 7, 16), w32(record + 11, 16), w32(record + 15, 1), memcpy(record + 19, rest, 8), memcpy(record + 0x23, (uint8_t[]){5, 4, 3, 2}, 4);
            MTLTextureDescriptor *t = descriptor_v2(d, record);
            BOOL turned = t.swizzle.red == MTLTextureSwizzleAlpha && t.swizzle.alpha == MTLTextureSwizzleRed;
            CHECK(turned == (family >= 3 && usage == 1), "channels in another order on Apple%ld, usage %u", (long)family, usage);
            CHECK(texture_ok(d, t), "no texture on Apple%ld, usage %u", (long)family, usage);
            t.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleAlpha, MTLTextureSwizzleBlue, MTLTextureSwizzleGreen, MTLTextureSwizzleRed);
            CHECK(usage != 1 || texture_ok(d, t) == (family >= 3), "a texture with its channels in another order on Apple%ld", (long)family);
        }
    }
    id<MTLDevice> strict = (id)other_gpu(r, 9, @{@"minimumLinearTextureAlignmentForPixelFormat:": @16, @"deviceLinearTextureAlignmentBytes": @64, @"deviceLinearReadOnlyTextureAlignmentBytes": @32}, nil);
    for (int read = 0; read < 2; read++) {
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:4 mipmapped:NO];
        t.usage = read ? MTLTextureUsageShaderRead : MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared;
        for (uint64_t at = 0; at <= 128; at += 8) {
            BOOL ok = at % (read ? 32 : 64) == 0;
            CHECK(linear_texture_fits(strict, t, 0, 256 + at, 1 << 16) == ok, "a texture on rows of %llu bytes", 256 + at);
            CHECK(linear_texture_fits(strict, t, at, 256, 1 << 16) == ok, "a texture %llu bytes into a buffer", at);
        }
    }
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    t.usage = MTLTextureUsageShaderRead;
    OtherTexture *from = [OtherTexture new];
    from->real = [r->device newTextureWithDescriptor:t];
    CHECK(from->real, "no texture");
    for (NSInteger family = 0; family <= 9; family += 3) {
        from->device = other_gpu(r, family, nil, nil);
        unsigned lacks = 0;
        for (uint32_t f = 1; f < FORMATS; f++) {
            BOOL has = format_is(gpu_of(from->device), f, FORMAT_HERE);
            from->format = (MTLPixelFormat)f, lacks += format_known(f) && !has;
            CHECK(view_ok((id)from, (MTLPixelFormat)f, MTLTextureType2D, NSMakeRange(0, 1), NSMakeRange(0, 1)) == has, "a view of format %u on Apple%ld", f, (long)family);
        }
        CHECK(family || lacks, "a GPU of no family has every format");
    }
    puts("other uses: ok");
}

/* The same, by way of the guest's records: a format this machine has and the replay's device has not */
static void test_other_records(HvReplay *r) {
    enum { HEAP = 70, BUFFER = 71 };
    id<MTLDevice> real = r->device;
    const Gpu *here = gpu_of(real);
    uint16_t format = FORMATS;
    NSInteger least = 4;
    while (format == FORMATS && (least -= 2) >= 0) { /* a virtual GPU may have no more formats than Apple2: then one of no family, which has none */
        const Gpu *gpu = gpu_of((id)other_gpu(r, least, nil, nil));
        for (format = 1; format < FORMATS && !(format_is(here, format, FORMAT_HERE) && !format_is(gpu, format, FORMAT_HERE) && pixel_bytes((MTLPixelFormat)format));) format++;
    }
    CHECK(format < FORMATS, "no format that another GPU lacks");
    for (int lacks = 0; lacks < 2; lacks++) {
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.size = 1 << 20, hd.storageMode = MTLStorageModePrivate, hd.type = MTLHeapTypePlacement;
        put_object(r, HEAP, [real newHeapWithDescriptor:hd]);
        put_object(r, BUFFER, [real newBufferWithLength:1 << 16 options:MTLResourceStorageModeShared]);
        r->device = (id)other_gpu(r, lacks ? least : (NSInteger)here->family, nil, nil);
        /* No memory of its own, in a heap, in a heap that is not there, over a buffer: where the description is */
        static const struct { uint32_t tag, from, at; } records[] = {{1, 0, 12}, {0x15, HEAP, 16}, {0x15, 99, 16}, {9, BUFFER, 32}};
        for (uint32_t i = 0; i < sizeof records / sizeof *records; i++) {
            uint8_t *p = at_page(P_RECORDS) + 0x800, *d = p + records[i].at;
            memset(p, 0, 256);
            w32(p, records[i].tag), w32(p + 12, records[i].from);
            if (records[i].tag == 9) w64(p + 24, 256);
            d[0] = 2, d[1] = 1, w16(d + 2, format), w32(d + 4, 16), w32(d + 8, 16), w32(d + 12, 1), w16(d + 16, 1), w16(d + 18, 1), w16(d + 20, 1), w16(d + 22, records[i].tag == 9 ? 0 : 0x20);
            HvObject *o = [HvObject new];
            [r makeLinearTexture:o at:(uint64_t)(p - mem) size:88 task:TASK];
            CHECK((o->object != nil) == !lacks, "record %u: %s", i, lacks ? "a texture the GPU has not" : "no texture");
        }
        r->device = real;
        [r->tasks removeAllObjects];
    }
    /* A pass into the layers of a texture, on GPUs with and without */
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    t.textureType = MTLTextureType2DArray, t.arrayLength = 4, t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModePrivate;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = [real newTextureWithDescriptor:t];
    for (NSInteger family = 4; family <= 5; family++) {
        r->device = (id)other_gpu(r, family, nil, nil);
        pass.renderTargetArrayLength = 4;
        CHECK([r passOK:pass] && pass.renderTargetArrayLength == (family == 4 ? 0 : 4), "%lu layers on Apple%ld", (unsigned long)pass.renderTargetArrayLength, (long)family);
    }
    r->device = real;
    /* Rows of a surface */
    for (int read = 0; read < 2; read++) {
        id<MTLDevice> d = (id)other_gpu(r, 9, @{@"iosurfaceTextureAlignmentBytes": @(64), @"iosurfaceReadOnlyTextureAlignmentBytes": @(32)}, nil);
        for (NSUInteger row = 256; row <= 320; row += 4) {
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(__bridge id)kIOSurfaceWidth: @64, (__bridge id)kIOSurfaceHeight: @4, (__bridge id)kIOSurfaceBytesPerElement: @4,
                                                                        (__bridge id)kIOSurfaceBytesPerRow: @(row)});
            CHECK(s, "no IOSurface with rows of %lu", (unsigned long)row);
            t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:4 mipmapped:NO];
            t.usage = read ? MTLTextureUsageShaderRead : MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModeShared;
            CHECK(iosurface_fits(d, s, 0, t) == (IOSurfaceGetBytesPerRow(s) % (read ? 32 : 64) == 0), "a texture on a surface with rows of %zu", IOSurfaceGetBytesPerRow(s));
            if (iosurface_fits(real, s, 0, t)) CHECK([real newTextureWithDescriptor:t iosurface:s plane:0], "no texture on a surface with rows of %zu", IOSurfaceGetBytesPerRow(s));
            CFRelease(s);
        }
    }
    puts("records for another GPU: ok");
}

/* Keeps the last description of a sampler it was given */
@interface NotedSamplers : OtherGPU {
@public
    MTLSamplerDescriptor *last;
}
@end
@implementation NotedSamplers
- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d {
    last = [d copy];
    return [NSObject new];
}
@end

/* Samplers of a GPU without borders, and pipelines' targets, patches and tiles */
static void test_other_states(HvReplay *r) {
    const Gpu *bare = gpu_of((id)other_gpu(r, 2, @{@"supportsBlackOrWhiteSamplerBorderColors": @NO, @"supportsMirrorClampToEdgeSamplerMode": @NO}, nil));
    const Gpu *full = gpu_of((id)other_gpu(r, 9, @{@"supportsBlackOrWhiteSamplerBorderColors": @YES, @"supportsMirrorClampToEdgeSamplerMode": @YES}, nil));
    static const uint8_t modes[] = {0, 0, 2, 3, 4, 4, 4};
    for (uint32_t i = 0; i < sizeof modes; i++) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.sAddressMode = d.tAddressMode = d.rAddressMode = (MTLSamplerAddressMode)i, d.borderColor = MTLSamplerBorderColorOpaqueWhite, d.compareFunction = MTLCompareFunctionLess;
        fit_sampler(full, d);
        CHECK(d.sAddressMode == i && d.tAddressMode == i && d.rAddressMode == i && d.borderColor == MTLSamplerBorderColorOpaqueWhite && d.compareFunction == MTLCompareFunctionLess, "address mode %u changed", i);
        fit_sampler(bare, d);
        CHECK(d.sAddressMode == modes[i] && d.tAddressMode == modes[i] && d.rAddressMode == modes[i] && d.borderColor == MTLSamplerBorderColorTransparentBlack && d.compareFunction == MTLCompareFunctionNever,
              "address mode %u is %lu", i, (unsigned long)d.sAddressMode);
    }
    /* By way of a record: {3, size, ref, bits, least and most detailed level}, here with a border on every side and a comparison */
    NotedSamplers *noted = [NotedSamplers new];
    id<MTLDevice> device = r->device;
    noted->real = device, noted->family = 2, noted->says = @{@"supportsBlackOrWhiteSamplerBorderColors": @NO, @"supportsMirrorClampToEdgeSamplerMode": @NO};
    uint8_t *p = at_page(P_RECORDS) + 0x800;
    memset(p, 0, 256), w32(p, 3), w64(p + 12, 1ull << 5 | 5ull << 8 | 5ull << 12 | 5ull << 16 | 2ull << 20 | 1ull << 31);
    r->device = (id)noted;
    CHECK([r makeSerialized:(uint64_t)(p - mem) length:28 task:TASK], "no sampler from a record");
    r->device = device;
    CHECK(noted->last.sAddressMode == 4 && noted->last.tAddressMode == 4 && noted->last.rAddressMode == 4 && noted->last.borderColor == MTLSamplerBorderColorTransparentBlack &&
          noted->last.compareFunction == MTLCompareFunctionNever, "a record's sampler asks for what the GPU has not");
    /* Colour, depth and stencil */
    for (uint32_t f = 1; f < FORMATS; f++) {
        const Gpu *gpu = gpu_of(r->device);
        if (!format_is(gpu, f, FORMAT_HERE)) continue; /* Metal has no descriptor with one */
        for (int place = 0; place < 3; place++) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            if (place == 0) d.colorAttachments[3].pixelFormat = (MTLPixelFormat)f;
            else if (place == 1) d.depthAttachmentPixelFormat = (MTLPixelFormat)f;
            else d.stencilAttachmentPixelFormat = (MTLPixelFormat)f;
            CHECK(render_pipeline_ok(gpu, d) == format_is(gpu, f, place == 0 ? FORMAT_COLOR : place == 1 ? FORMAT_DEPTH : FORMAT_STENCIL), "format %u in place %d of a pipeline", f, place);
        }
    }
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    static const struct { uint16_t depth, stencil; BOOL ok; } both[] = {{252, 253, YES}, {260, 260, YES}, {260, 253, NO}, {252, 260, NO}, {260, 0, YES}, {0, 260, YES}};
    for (uint32_t i = 0; i < sizeof both / sizeof *both; i++) {
        d.depthAttachmentPixelFormat = both[i].depth, d.stencilAttachmentPixelFormat = both[i].stencil;
        CHECK(render_pipeline_ok(full, d) == both[i].ok, "depth %u with stencil %u", both[i].depth, both[i].stencil);
    }
    /* A layer chosen by the vertex function, of targets with one sample or four */
    id<MTLLibrary> lib = [r->device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nstruct O { float4 at [[position]]; uint layer [[render_target_array_index]]; };\n"
                                                          "vertex O layered(uint i [[vertex_id]]) { return {float4(0), i}; }\nvertex float4 flat_(uint i [[vertex_id]]) { return float4(i); }\n" options:nil error:NULL];
    const Gpu *apart = gpu_of((id)other_gpu(r, 6, @{@"supportsTexture2DMultisampleArray": @NO}, nil));
    CHECK(lib, "no library");
    d = [MTLRenderPipelineDescriptor new];
    for (uint32_t i = 0; i < 4; i++) {
        d.vertexFunction = [lib newFunctionWithName:i & 1 ? @"layered" : @"flat_"], d.rasterSampleCount = i & 2 ? 4 : 1;
        BOOL told = [(id)d.vertexFunction respondsToSelector:sel_registerName("renderTargetArrayIndexType")];
        CHECK(render_pipeline_ok(full, d) || !full->samples_array, "pipeline %u where layers can have samples", i);
        CHECK(render_pipeline_ok(apart, d) == (i != 3 || !told), "pipeline %u where layers have one sample", i);
    }
    /* The room for a pixel, where it has a limit: 64 bytes */
    const Gpu *narrow = gpu_of((id)other_gpu(r, 9, @{@"maxFramebufferStorageBits": @512}, @[@"isLargeMRTSupported"]));
    static const struct { uint16_t format; uint32_t n; BOOL ok; } wide[] = {{125, 4, YES}, {125, 5, NO}, {115, 8, YES}, {80, 8, YES}};
    for (uint32_t i = 0; i < sizeof wide / sizeof *wide; i++) {
        MTLTileRenderPipelineDescriptor *tile = [MTLTileRenderPipelineDescriptor new];
        for (uint32_t k = 0; k < wide[i].n; k++) tile.colorAttachments[k].pixelFormat = wide[i].format;
        CHECK(tile_pipeline_ok(narrow, tile) == wide[i].ok, "%u targets of format %u", wide[i].n, wide[i].format);
        CHECK(!tile_pipeline_ok(bare, tile), "a tile pipeline on Apple2");
    }
    puts("states for another GPU: ok");
}

/* Sizes Metal does not make a texture of: it would end the process */
static void test_display_textures(HvReplay *r) {
    static const struct { uint64_t w, h, row; } sizes[] = {{0, 1, 256}, {1, 0, 256}, {40000, 1, 160000}, {1, 40000, 256}, {64, 3, 1ull << 63}, {64, 64, 128}};
    for (uint32_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        describe(i, 1 << 24, 0, sizes[i].w, sizes[i].h, sizes[i].row, 'BGRA');
        [r showOnLayer:i];
        HvObject *s = r->surfaces[@(i)];
        CHECK(s && !s->scanout, "surface %u has a display texture", i);
    }
    [r->surfaces removeAllObjects];
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    CHECK(linear_texture_fits(r->device, t, 0, 256, 63 * 256 + 256), "64x64 on rows of 256 refused");
    CHECK(linear_texture_fits(r->device, t, 256, 512, 256 + 63 * 512 + 256), "a last row of only its pixels refused");
    CHECK(!linear_texture_fits(r->device, t, 256, 512, 255 + 63 * 512 + 256), "one byte too few taken");
    CHECK(!linear_texture_fits(r->device, t, 0 - 4096ull, 256, 1 << 20), "an offset whose end wraps taken");
    puts("display textures: ok");
}

/* ---- kinds of objects, places in tables ---- */

/* An encoder that takes any call of a Metal encoder protocol, and notes the objects and the range it was given */
@interface NotedCalls : NSObject {
@public
    Protocol *takes;
    unsigned count;      /* calls */
    unsigned objects;    /* of them, with an object, or with a list whose first is one */
    __unsafe_unretained id object;
    NSRange range;
}
@end
@implementation NotedCalls
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    struct objc_method_description d = protocol_getMethodDescription(takes, sel, YES, YES);
    if (!d.types) d = protocol_getMethodDescription(takes, sel, NO, YES);
    return d.types ? [NSMethodSignature signatureWithObjCTypes:d.types] : [super methodSignatureForSelector:sel];
}
- (void)forwardInvocation:(NSInvocation *)call {
    count++;
    object = nil, range = NSMakeRange(0, 0);
    for (NSUInteger i = 2; i < call.methodSignature.numberOfArguments; i++) {
        const char *type = [call.methodSignature getArgumentTypeAtIndex:i];
        while (*type == 'r' || *type == 'n') type++;
        __unsafe_unretained id x = nil;
        if (*type == '@') [call getArgument:&x atIndex:(NSInteger)i];
        else if (type[0] == '^' && type[1] == '@') {
            __unsafe_unretained id *list = NULL;
            [call getArgument:&list atIndex:(NSInteger)i];
            if (list) x = list[0];
        } else if (!strcmp(type, @encode(NSRange))) [call getArgument:&range atIndex:(NSInteger)i];
        if (x) objects++, object = x;
    }
}
@end
static NotedCalls *noted(uint32_t tag) {
    NotedCalls *e = [NotedCalls new];
    e->takes = tag < 200 ? @protocol(MTLRenderCommandEncoder) : tag < 300 ? @protocol(MTLComputeCommandEncoder) : @protocol(MTLBlitCommandEncoder);
    return e;
}
static void call_on(HvReplay *r, NotedCalls *e, uint32_t tag, Rec rec) {
    if (tag < 200) [r render:(id)e tag:tag rec:rec task:TASK];
    else if (tag < 300) [r compute:(id)e tag:tag rec:rec task:TASK];
    else [r blit:(id)e tag:tag rec:rec task:TASK];
}

/* Each call given each kind of object: only the kinds it takes are passed on */
static void test_kinds(HvReplay *r) {
    enum { FIRST = 30, KINDS = 9 };
    static const char *const names[KINDS] = {"buffer", "texture", "heap", "sampler", "render pipeline", "compute pipeline", "depth state", "fence", "tile pipeline"};
    enum { B = 1, T = 2, H = 4, S = 8, R = 16, C = 32, D = 64, F = 128, P = 256 };
    id<MTLDevice> d = r->device;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.size = 1 << 16, hd.storageMode = MTLStorageModePrivate, hd.type = MTLHeapTypePlacement;
    id<MTLLibrary> lib = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nvertex float4 v() { return 0; }\nfragment float4 f() { return 0; }\nkernel void k() {}\n"
                                        options:nil error:NULL];
    MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [lib newFunctionWithName:@"v"], rd.fragmentFunction = [lib newFunctionWithName:@"f"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLFunction> kernel = [lib newFunctionWithName:@"k"];
    id render = rd.vertexFunction ? [d newRenderPipelineStateWithDescriptor:rd error:NULL] : nil, tile = rd.vertexFunction ? [d newRenderPipelineStateWithDescriptor:rd error:NULL] : nil;
    if (tile == render) tile = nil;
    if (tile) objc_setAssociatedObject(tile, &kind_key, @(KIND_TILE), OBJC_ASSOCIATION_RETAIN); /* what makes one a tile pipeline here */
    id objects[KINDS] = {[d newBufferWithLength:4096 options:MTLResourceStorageModeShared], [d newTextureWithDescriptor:td], [d newHeapWithDescriptor:hd],
                         [d newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], render, kernel ? [d newComputePipelineStateWithFunction:kernel error:NULL] : nil,
                         [d newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]], [d newFence], tile};
    for (uint32_t k = 0; k < KINDS; k++) {
        if (!objects[k]) { printf("kinds: no %s on this device\n", names[k]); continue; }
        CHECK(kind_of(put_object(r, FIRST + k, objects[k])) != KIND_OTHER, "a %s is of no kind", names[k]);
    }
    /* Where the ref is in the record, and a count that comes with it */
    static const struct { uint32_t tag, ref, count_at, takes; } calls[] = {
        {24, 0, 0, F}, {25, 0, 0, F}, {27, 8, 0, H}, {134, 4, 0, H}, {104, 0, 0, D}, {116, 0, 0, R | P}, {122, 0, 0, B}, {110, 8, 4, B}, {125, 8, 4, B}, {157, 8, 4, B},
        {165, 8, 4, B}, {114, 8, 4, T}, {161, 8, 4, T}, {129, 8, 4, T}, {112, 8, 4, S}, {127, 8, 4, S}, {113, 8, 4, S}, {128, 8, 4, S}, {135, 8, 0, B | T}, {137, 8, 0, B | T},
        {6, 4, 0, B}, {7, 4, 0, B}, {8, 4, 0, B}, {9, 4, 0, B}, {10, 4, 0, B}, {11, 4, 0, B}, {16, 0, 0, B}, {12, 16, 0, B}, {13, 4, 0, B}, {208, 0, 0, C}, {212, 0, 0, F}, {213, 0, 0, F},
        {203, 8, 4, B}, {206, 8, 4, T}, {204, 8, 4, S}, {306, 0, 0, B}, {307, 0, 0, T}, {316, 0, 0, F}, {317, 0, 0, F}};
    for (uint32_t i = 0; i < sizeof calls / sizeof *calls; i++)
        for (uint32_t k = 0; k < KINDS; k++) {
            if (!objects[k]) continue;
            uint8_t *p = tail(96);
            if (calls[i].ref == 8 || calls[i].tag == 27 || calls[i].tag == 134) w32(p + calls[i].count_at, 1);
            w32(p + calls[i].ref, FIRST + k);
            NotedCalls *e = noted(calls[i].tag);
            r->pipeline_set = r->patches_set = r->tess_factors = YES;
            call_on(r, e, calls[i].tag, (Rec){p, 96});
            BOOL takes = calls[i].takes >> k & 1;
            CHECK(e->objects == takes && (!takes || e->object == objects[k]), "call %u with a %s: %u objects passed on", calls[i].tag, names[k], e->objects);
        }
    /* Copies take one of each */
    for (uint32_t k = 0; k < KINDS; k++) {
        NotedCalls *e = noted(300);
        uint8_t *p = tail(0x58);
        w32(p, FIRST), w32(p + 4, FIRST + k), w64(p + 0x10, 256), w64(p + 0x20, 1), w64(p + 0x28, 1), w64(p + 0x30, 1);
        if (objects[k]) call_on(r, e, 300, (Rec){p, 0x58});
        CHECK(e->count == (objects[k] && k == 1), "a copy into a %s", names[k]);
    }
    /* A pass on something that is no texture */
    for (uint32_t k = 0; k < KINDS; k++) {
        if (k == 1 || !objects[k]) continue;
        uint8_t *p = tail(0x4c + 0x3c);
        w32(p + 0x4c, FIRST + k);
        Rec pass = {p, 0x4c + 0x3c};
        CHECK(![r beginPass:pass task:TASK commandBuffer:(id)[NSObject new]], "a pass on a %s", names[k]);
    }
    /* A draw needs a render pipeline, and a tile dispatch a tile one */
    for (int with_tile = 0; with_tile < 2; with_tile++) {
        if (!render || !tile) { puts("kinds of pipeline: skipped, this device made none"); break; }
        NotedCalls *e = noted(0);
        r->pipeline_set = r->patches_set = r->tile_set = NO;
        uint8_t *p = tail(4);
        w32(p, FIRST + (with_tile ? 8 : 4));
        call_on(r, e, 116, (Rec){p, 4});
        e->count = 0;
        call_on(r, e, 1, (Rec){tail(8), 8});
        CHECK(e->count == (with_tile ? 0u : 1u), "a draw with a %s pipeline", with_tile ? "tile" : "render");
        e->count = 0;
        p = tail(24), w64(p, 1), w64(p + 8, 1), w64(p + 16, 1);
        call_on(r, e, 155, (Rec){p, 24});
        CHECK(e->count == (with_tile ? 1u : 0u), "a tile dispatch with a %s pipeline", with_tile ? "tile" : "render");
    }
    r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = NO;
    [r->tasks removeAllObjects];
    puts("kinds: ok");
}

/* Draws and dispatches: counts, sizes and places in a buffer of 64 bytes, at their limits and past them */
static void test_draws(HvReplay *r) {
    enum { BUFFER = 30, B = BUFFER };
    static const struct { uint32_t tag, size; struct { uint32_t at, bytes; uint64_t v; } f[7]; BOOL ok; } draws[] = {
        {6, 24, {{4, 4, B}, {8, 8, 32}}, YES}, {6, 24, {{4, 4, B}, {8, 8, 33}}, NO}, {6, 24, {{2, 2, 1}, {4, 4, B}, {8, 8, 16}}, YES}, {6, 24, {{2, 2, 1}, {4, 4, B}, {8, 8, 17}}, NO},
        {6, 24, {{4, 4, B}, {8, 8, 1}, {16, 8, 62}}, YES}, {6, 24, {{4, 4, B}, {8, 8, 1}, {16, 8, 64}}, NO}, {6, 24, {{4, 4, B}, {8, 8, 1ull << 63}}, NO}, {6, 24, {{4, 4, B}, {8, 8, 2}, {16, 8, ~0ull - 1}}, NO},
        {7, 12, {{4, 4, B}, {8, 2, 32}}, YES}, {7, 12, {{4, 4, B}, {8, 2, 32}, {10, 2, 2}}, NO},
        {8, 32, {{4, 4, B}, {8, 8, 32}, {24, 8, 1}}, YES}, {8, 32, {{4, 4, B}, {8, 8, 33}, {24, 8, 1}}, NO},
        {9, 14, {{4, 4, B}, {8, 2, 32}, {12, 2, 1}}, YES}, {9, 14, {{4, 4, B}, {8, 2, 33}, {12, 2, 1}}, NO},
        {10, 48, {{4, 4, B}, {8, 8, 32}, {16, 8, 16}, {24, 8, 1}}, YES}, {10, 48, {{4, 4, B}, {8, 8, 32}, {16, 8, 17}, {24, 8, 1}}, NO}, {28, 48, {{4, 4, B}, {8, 8, 66}, {24, 8, 1}}, NO},
        {11, 18, {{4, 4, B}, {8, 2, 32}, {10, 2, 16}, {12, 2, 1}}, YES}, {11, 18, {{4, 4, B}, {8, 2, 32}, {10, 2, 17}, {12, 2, 1}}, NO}, {29, 18, {{4, 4, B}, {8, 2, 66}, {12, 2, 1}}, NO},
        {16, 16, {{0, 4, B}, {8, 8, 48}}, YES}, {16, 16, {{0, 4, B}, {8, 8, 49}}, NO}, {16, 16, {{0, 4, B}, {8, 8, ~0ull - 7}}, NO},
        {17, 28, {{4, 4, B}, {8, 4, B}, {20, 8, 44}}, YES}, {17, 28, {{4, 4, B}, {8, 4, B}, {20, 8, 45}}, NO}, {17, 28, {{4, 4, B}, {8, 4, B}, {12, 8, 64}}, NO},
        /* Patches: their numbers in the buffer, 4 bytes each, and up to 32 control points */
        {12, 46, {{8, 8, 16}, {16, 4, B}, {44, 2, 32}}, YES}, {12, 46, {{8, 8, 16}, {16, 4, B}, {44, 2, 33}}, NO}, {12, 46, {{8, 8, 17}, {16, 4, B}}, NO}, {12, 46, {{0, 8, 8}, {8, 8, 9}, {16, 4, B}}, NO},
        {12, 46, {{0, 8, ~0ull}, {8, 8, 2}, {16, 4, B}}, NO}, {12, 46, {{8, 8, 1}, {16, 4, B}, {20, 8, 68}}, NO}, {12, 46, {{8, 8, 1000}, {44, 2, 3}}, YES},
        {13, 16, {{2, 2, 16}, {4, 4, B}, {14, 2, 3}}, YES}, {13, 16, {{2, 2, 17}, {4, 4, B}, {14, 2, 3}}, NO}, {13, 16, {{2, 2, 1}, {14, 2, 33}}, NO},
        {14, 58, {{8, 8, 16}, {16, 4, B}, {28, 4, B}, {32, 8, 62}, {56, 2, 3}}, YES}, {14, 58, {{8, 8, 17}, {16, 4, B}, {28, 4, B}, {56, 2, 3}}, NO}, {14, 58, {{8, 8, 1}, {28, 4, B}, {32, 8, 63}, {56, 2, 3}}, NO},
        {15, 22, {{2, 2, 16}, {4, 4, B}, {10, 4, B}, {14, 2, 62}, {20, 2, 3}}, YES}, {15, 22, {{2, 2, 17}, {4, 4, B}, {10, 4, B}, {20, 2, 3}}, NO}, {15, 22, {{2, 2, 1}, {10, 4, B}, {14, 2, 63}}, NO},
        {18, 26, {{4, 4, B}, {16, 8, 48}, {24, 2, 3}}, YES}, {18, 26, {{4, 4, B}, {16, 8, 49}, {24, 2, 3}}, NO}, {18, 26, {{4, 4, B}, {24, 2, 33}}, NO},
        {19, 38, {{4, 4, B}, {8, 4, B}, {28, 8, 48}, {36, 2, 3}}, YES}, {19, 38, {{4, 4, B}, {8, 4, B}, {28, 8, 49}, {36, 2, 3}}, NO}, {19, 38, {{4, 4, B}, {8, 4, B}, {20, 8, 63}, {36, 2, 3}}, NO},
        /* Threads in a tile and in a threadgroup */
        {155, 24, {{0, 8, 32}, {8, 8, 32}, {16, 8, 1}}, YES}, {155, 24, {{0, 8, 33}, {8, 8, 1}, {16, 8, 1}}, NO}, {155, 24, {{8, 8, 1}, {16, 8, 1}}, NO}, {155, 24, {{0, 8, 1}, {8, 8, ~0ull}, {16, 8, 1}}, NO},
        {155, 24, {{0, 8, 1}, {8, 8, 1}, {16, 8, 2}}, NO}, {162, 72, {{0, 8, 16}, {8, 8, 16}, {16, 8, 1}}, YES}, {162, 72, {{0, 8, 16}, {8, 8, 0}, {16, 8, 1}}, NO},
        {200, 48, {{0, 8, 1}, {24, 8, 32}, {32, 8, 32}, {40, 8, 1}}, YES}, {200, 48, {{0, 8, 1}, {24, 8, 33}, {32, 8, 32}, {40, 8, 1}}, NO}, {200, 48, {{0, 8, 1}, {32, 8, 1}, {40, 8, 1}}, NO},
        {202, 48, {{0, 8, 1}, {24, 8, 1024}, {32, 8, 1}, {40, 8, 1}}, YES}, {202, 48, {{0, 8, 1}, {24, 8, 1ull << 32}, {32, 8, 1ull << 32}, {40, 8, 1}}, NO}};
    put_object(r, BUFFER, [r->device newBufferWithLength:64 options:MTLResourceStorageModeShared]);
    for (uint32_t i = 0; i < sizeof draws / sizeof *draws; i++) {
        uint8_t *p = tail(draws[i].size);
        for (uint32_t k = 0; k < 7; k++) memcpy(p + draws[i].f[k].at, &draws[i].f[k].v, draws[i].f[k].bytes);
        NotedCalls *e = noted(draws[i].tag);
        r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = YES;
        call_on(r, e, draws[i].tag, (Rec){p, draws[i].size});
        CHECK(e->count == draws[i].ok, "draw %u, call %u: %u made", i, draws[i].tag, e->count);
    }
    /* Factors: 8 bytes for the least patch */
    static const struct { uint64_t off; BOOL ok; } factors[] = {{0, YES}, {56, YES}, {57, NO}, {~0ull - 3, NO}};
    for (uint32_t i = 0; i < 4; i++) {
        uint8_t *p = tail(20);
        w32(p, BUFFER), w64(p + 4, factors[i].off);
        NotedCalls *e = noted(122);
        call_on(r, e, 122, (Rec){p, 20});
        CHECK(r->tess_factors == factors[i].ok && e->count == factors[i].ok, "factors at %llu", factors[i].off);
    }
    r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = NO;
    [r->tasks removeAllObjects];
    puts("draws: ok");
}

/* Real pipelines, from records as the guest's driver sends them: which draws each lets through */
static void test_pipelines(HvReplay *r) {
    static const uint32_t refs[FUZZ_FUNCTIONS] = {1, 2, 3, 4, 5}, tags[4] = {0xe, 0xb, 0xe, 0x33};
    enum { FIRST = 10, FACTORS = 20 };
    static FuzzPipelines made;
    if (fuzz_pipelines_make(&made, refs)) { puts("pipelines: skipped, this Metal does not serialize them"); return; }
    uint8_t *p = at_page(P_RECORDS);
    for (uint32_t i = 0; i < FUZZ_FUNCTIONS; i++, p += 0x200) {
        memcpy(at_page(P_DATA + i), made.library[i], made.library_len[i]);
        w64(p, (uint64_t)(P_DATA + i) * PAGE), w32(p + 8, made.library_len[i]), w32(p + 12, 0xf), w32(p + 16, 20);
        list_entry(refs[i], OBJ_FUNCTION, 20, (uint64_t)(p - mem));
    }
    for (uint32_t i = 0; i < 4; i++, p += 0x200) {
        uint32_t n = made.descriptor_len[i];
        w32(p, tags[i]), w32(p + 4, 16 + n), w32(p + 8, 0), w32(p + 12, n), memcpy(p + 16, made.descriptor[i], n);
        list_entry(FIRST + i, 7, 16 + n, (uint64_t)(p - mem));
    }
    put_object(r, FACTORS, [r->device newBufferWithLength:64 options:MTLResourceStorageModeShared]);
    static const char *const names[] = {"render", "compute", "patch", "tile"};
    static const uint32_t kinds[] = {KIND_RENDER, KIND_COMPUTE, KIND_PATCHES, KIND_TILE};
    BOOL have[4];
    for (uint32_t i = 0; i < 4; i++) {
        HvObject *o = made.descriptor_len[i] ? [r object:FIRST + i task:TASK] : nil;
        have[i] = o && o->object;
        if (!have[i]) printf("pipelines: no %s one on this device\n", names[i]);
        else CHECK(kind_of(o) == kinds[i], "the %s pipeline is of kind %x", names[i], kind_of(o));
    }
    /* And for a GPU with neither patches nor tiles */
    id<MTLDevice> real = r->device;
    for (NSInteger family = 2; family <= 4; family++) {
        if (family > (NSInteger)gpu_of(real)->family) break;
        r->device = (id)other_gpu(r, family, nil, nil);
        for (uint32_t i = 0; i < 4; i++) {
            if (!have[i]) continue;
            BOOL ok = i == 2 ? family >= 3 : i == 3 ? family >= 4 : YES;
            uint64_t at = (uint64_t)P_RECORDS * PAGE + (FUZZ_FUNCTIONS + i) * 0x200;
            CHECK(([r makeSerialized:at length:16 + made.descriptor_len[i] task:TASK] != nil) == ok, "the %s pipeline on Apple%ld", names[i], (long)family);
        }
        r->device = real;
    }
    /* Pipelines set in turn, with factors or not, then a draw of primitives, one of patches and a tile dispatch */
    static const struct { int first, then; BOOL factors, primitives, patches; } turns[] = {
        {0, -1, YES, YES, NO}, {2, -1, YES, NO, YES}, {2, -1, NO, NO, NO}, {3, -1, YES, NO, NO}, {0, 3, YES, NO, NO}, {2, 3, YES, NO, NO}, {0, 2, YES, NO, YES}, {2, 0, YES, YES, NO}, {3, 0, NO, YES, NO}};
    for (uint32_t i = 0; i < sizeof turns / sizeof *turns; i++) {
        if (!have[turns[i].first] || (turns[i].then >= 0 && !have[turns[i].then])) continue;
        r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = NO;
        NotedCalls *e = noted(0);
        uint8_t *q = tail(4);
        w32(q, FIRST + (uint32_t)turns[i].first), call_on(r, e, 116, (Rec){q, 4});
        if (turns[i].then >= 0) w32(q, FIRST + (uint32_t)turns[i].then), call_on(r, e, 116, (Rec){q, 4});
        q = tail(20), w32(q, FACTORS);
        if (turns[i].factors) call_on(r, e, 122, (Rec){q, 20});
        e->count = 0, call_on(r, e, 1, (Rec){tail(8), 8});
        CHECK(e->count == turns[i].primitives, "turn %u: %u draws of primitives", i, e->count);
        q = tail(16), w16(q + 2, 1), w16(q + 10, 1), w16(q + 14, 3);
        e->count = 0, call_on(r, e, 13, (Rec){q, 16});
        CHECK(e->count == turns[i].patches, "turn %u: %u draws of patches", i, e->count);
        q = tail(24), w64(q, 16), w64(q + 8, 16), w64(q + 16, 1);
        e->count = 0, call_on(r, e, 155, (Rec){q, 24});
        CHECK(e->count == (turns[i].first == 3 || turns[i].then == 3), "turn %u: %u tile dispatches", i, e->count);
    }
    /* A library whose lists are not whole makes no function: each of the first ones' sizes and places */
    p = at_page(P_RECORDS);
    static const uint8_t places[] = {0x18, 0x20, 0x28, 0x30, 0x38, 0x40, 0x58, 0x5c};
    for (uint32_t i = 0; i < sizeof places; i++) {
        uint8_t *lib = at_page(P_DATA);
        memcpy(lib, made.library[0], made.library_len[0]);
        CHECK([r makeFunction:(uint64_t)(p - mem) task:TASK], "no function from a whole library");
        w32(lib + places[i], 0x00ffffff);
        CHECK(![r makeFunction:(uint64_t)(p - mem) task:TASK], "a function from a library with a wrong %#x", places[i]);
    }
    r->pipeline_set = r->patches_set = r->tile_set = r->tess_factors = NO;
    [r->tasks removeAllObjects];
    puts("pipelines: ok");
}

/* ---- encoders ---- */

@interface NotedQueue : NSObject { /* a queue and its one command buffer */
@public
    NotedCalls *compute, *blit;
    void (^handler)(id);
}
@end
@implementation NotedQueue
- (id)commandBuffer { return self; }
- (id)computeCommandEncoder { return compute = noted(200); }
- (id)blitCommandEncoder { return blit = noted(300); }
- (void)addCompletedHandler:(void (^)(id))block { handler = block; }
- (id)error { return nil; }
- (void)commit { handler(self); }
@end

/* A buffer of calls that says it goes on with the last one's encoder, but is for one of another type, gets its own */
static void test_continued(HvReplay *r) {
    enum { BUFFER = 30 };
    put_object(r, BUFFER, [r->device newBufferWithLength:64 options:MTLResourceStorageModeShared]);
    uint8_t *p = at_page(P_RECORDS), *q = p + 64;
    memset(p, 0, 256);
    w32(p + 4, 1 | 1 << 16);                              /* compute, more to come; no calls */
    w32(q, 32), w32(q + 4, 2 | 1 << 8);                   /* blit, continued: a fill */
    w32(q + 8, 306), w32(q + 12, 32), w32(q + 16, BUFFER), w64(q + 28, 64);
    uint32_t a[11] = {TASK, 0, 2};
    uint64_t parts[4] = {(uint64_t)(p - mem), 8, (uint64_t)(q - mem), 40};
    memcpy(a + 3, parts, sizeof parts);
    NotedQueue *queue = [NotedQueue new];
    id real = r->queue, last = r->last_cb;
    r->queue = (id)queue;
    CHECK([r exec:a length:sizeof a channel:0 stamp:0], "not committed");
    r->queue = real, r->last_cb = last;
    CHECK(queue->compute && queue->compute->count == 1, "the compute encoder was not only ended");
    CHECK(queue->blit && queue->blit->count == 2, "no fill in an encoder of its own");
    [r->tasks removeAllObjects];
    puts("continued encoders: ok");
}

/* The last place of each table, and past it */
static void test_places(HvReplay *r) {
    static const struct { uint32_t tag, places, each; } lists[] = {
        {110, 31, 12}, {125, 31, 12}, {157, 31, 12}, {165, 31, 20}, {203, 31, 12}, {114, 128, 4}, {129, 128, 4}, {161, 128, 4}, {206, 128, 4},
        {112, 16, 4}, {127, 16, 4}, {204, 16, 4}, {113, 16, 12}, {128, 16, 12}};
    for (uint32_t i = 0; i < sizeof lists / sizeof *lists; i++) {
        uint32_t most = lists[i].places;
        const struct { uint32_t index, count; BOOL ok; } spans[] = {{0, 1, YES}, {0, most, YES}, {most - 1, 1, YES}, {most - 1, 2, NO}, {most, 1, NO}, {1, most, NO}, {0xffffffff, 1, NO}, {0x80000000, 2, NO}};
        for (uint32_t k = 0; k < sizeof spans / sizeof *spans; k++) {
            uint32_t bytes = 8 + spans[k].count * lists[i].each;
            uint8_t *p = tail(bytes);
            w32(p, spans[k].index), w32(p + 4, spans[k].count);
            NotedCalls *e = noted(lists[i].tag);
            call_on(r, e, lists[i].tag, (Rec){p, bytes});
            /* A GPU with a shorter table of textures gets those that it has room for. */
            uint32_t want = !spans[k].ok ? 0 : most == 128 ? textures_that_fit(gpu_of(r->device), spans[k].index, spans[k].count) : spans[k].count;
            CHECK(e->count == (want > 0), "call %u: %u at %u", lists[i].tag, spans[k].count, spans[k].index);
            CHECK(!want || (e->range.location == spans[k].index && e->range.length == want), "call %u: another range", lists[i].tag);
        }
    }
    static const uint32_t offsets[] = {111, 126, 166, 207}, at[] = {0, 30, 31, 0xffffffff};
    for (uint32_t i = 0; i < 4; i++)
        for (uint32_t k = 0; k < 4; k++) {
            uint8_t *p = tail(20);
            w32(p, at[k]);
            NotedCalls *e = noted(offsets[i]);
            call_on(r, e, offsets[i], (Rec){p, 20});
            CHECK(e->count == (k < 2), "call %u at %u", offsets[i], at[k]);
        }
    static const struct { uint64_t length; uint32_t index; BOOL ok; } groups[] = {{16, 0, YES}, {16, 30, YES}, {16, 31, NO}, {16, 0xffffffff, NO}, {1ull << 40, 0, NO}};
    for (uint32_t i = 0; i < sizeof groups / sizeof *groups; i++) {
        uint8_t *p = tail(12);
        w64(p, groups[i].length), w32(p + 8, groups[i].index);
        NotedCalls *e = noted(211);
        call_on(r, e, 211, (Rec){p, 12});
        CHECK(e->count == groups[i].ok, "%llu bytes of threadgroup memory at %u", groups[i].length, groups[i].index);
    }
    for (uint32_t n = 16; n < 18; n++) {
        NotedCalls *e = noted(0);
        call_on(r, e, 118, (Rec){tail(n * sizeof(MTLScissorRect)), n * sizeof(MTLScissorRect)});
        call_on(r, e, 131, (Rec){tail(n * sizeof(MTLViewport)), n * sizeof(MTLViewport)});
        CHECK(e->count == (n == 16 ? 2u : 0u), "%u rectangles and viewports: %u calls", n, e->count);
    }
    for (uint32_t primitive = 3; primitive < 7; primitive++) {
        uint8_t *p = tail(8);
        w32(p, primitive);
        NotedCalls *e = noted(0);
        r->pipeline_set = YES;
        call_on(r, e, 1, (Rec){p, 8});
        CHECK(e->count == (primitive <= 4), "a draw of primitive %u", primitive);
    }
    r->pipeline_set = NO;
    puts("places in tables: ok");
}

/* ---- render passes ---- */

@interface NotedPasses : NSObject {
@public
    MTLRenderPassDescriptor *pass;
}
@end
@implementation NotedPasses
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d { pass = d; return self; }
@end

static void test_passes(HvReplay *r) {
    enum { FLAT = 40, DEEP = 41, STENCIL = 42 };
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    t.mipmapLevelCount = 2, t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModePrivate;
    put_object(r, FLAT, [r->device newTextureWithDescriptor:t]);
    t.textureType = MTLTextureType3D, t.depth = 8;
    put_object(r, DEEP, [r->device newTextureWithDescriptor:t]);
    static const struct { uint32_t ref; uint16_t level, slice, plane, load, store, options; uint32_t tile_w, tile_h; BOOL ok; } passes[] = {
        {FLAT, 0, 0, 0, 2, 1, 0, 0, 0, YES}, {FLAT, 1, 0, 0, 1, 1, 0, 32, 32, YES}, {FLAT, 0, 0, 0, 0, 0, 0, 16, 16, YES}, {FLAT, 0, 0, 0, 0, 0, 0, 32, 16, YES},
        {DEEP, 0, 0, 7, 2, 1, 0, 0, 0, YES}, {DEEP, 1, 0, 3, 2, 1, 0, 0, 0, YES},
        {FLAT, 2, 0, 0, 2, 1, 0, 0, 0, NO}, {FLAT, 0, 1, 0, 2, 1, 0, 0, 0, NO}, {FLAT, 0, 0, 1, 2, 1, 0, 0, 0, NO}, {DEEP, 1, 0, 4, 2, 1, 0, 0, 0, NO}, {DEEP, 0, 0, 8, 2, 1, 0, 0, 0, NO},
        {FLAT, 0, 0, 0, 3, 1, 0, 0, 0, NO}, {FLAT, 0, 0, 0, 2, 4, 0, 0, 0, YES}, {FLAT, 0, 0, 0, 2, 5, 0, 0, 0, NO}, {FLAT, 0, 0, 0, 2, 1, 1, 0, 0, YES}, {FLAT, 0, 0, 0, 2, 1, 8, 0, 0, NO}, {FLAT, 0, 0, 0, 2, 1, 0, 17, 17, NO}, {FLAT, 0, 0, 0, 2, 1, 0, 32, 0, NO}};
    for (uint32_t i = 0; i < sizeof passes / sizeof *passes; i++) {
        uint8_t *p = tail(0x248), *c = p + 0x4c;
        w32(c, passes[i].ref), w16(c + 8, passes[i].level), w16(c + 10, passes[i].slice), w16(c + 12, passes[i].plane);
        w16(c + 20, passes[i].load), w16(c + 22, passes[i].store), w16(c + 24, passes[i].options);
        w64(p + 0x230, 100000), w64(p + 0x238, 100000), w64(p + 0x240, 16);
        r->pre_tile_w = passes[i].tile_w, r->pre_tile_h = passes[i].tile_h;
        NotedPasses *cb = [NotedPasses new];
        id e = [r beginPass:(Rec){p, 0x248} task:TASK commandBuffer:(id)cb];
        CHECK((e != nil) == passes[i].ok && (cb->pass != nil) == passes[i].ok, "pass %u: %s", i, e ? "taken" : "refused");
        if (!e) continue;
        NSUInteger layers = gpu_of(r->device)->family < 5 ? 0 : passes[i].ref == FLAT ? 1 : (8 >> passes[i].level) - passes[i].plane;
        CHECK(cb->pass.renderTargetWidth == 64u >> passes[i].level && cb->pass.renderTargetHeight == 16 && cb->pass.renderTargetArrayLength == layers, "pass %u draws %lux%lu, %lu layers", i,
              (unsigned long)cb->pass.renderTargetWidth, (unsigned long)cb->pass.renderTargetHeight, (unsigned long)cb->pass.renderTargetArrayLength);
    }
    /* A resolve with nothing to resolve to is a store, for depth as for colour */
    t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:64 height:64 mipmapped:NO];
    t.usage = MTLTextureUsageRenderTarget, t.storageMode = MTLStorageModePrivate;
    put_object(r, FLAT, [r->device newTextureWithDescriptor:t]);
    uint8_t *p = tail(0x48);
    w32(p, FLAT), w16(p + 22, MTLStoreActionMultisampleResolve);
    NotedPasses *cb = [NotedPasses new];
    Rec pass = {p, 0x48};
    CHECK([r beginPass:pass task:TASK commandBuffer:(id)cb] && cb->pass.depthAttachment.storeAction == MTLStoreActionStore, "a depth resolve to nothing");
    /* Depth alone may store its samples' places, and stencil has no options */
    t.pixelFormat = MTLPixelFormatStencil8;
    put_object(r, STENCIL, [r->device newTextureWithDescriptor:t]);
    static const struct { BOOL stencil; uint16_t store, options; BOOL ok; } stores[] = {
        {NO, 1, 0, YES}, {NO, 4, 0, YES}, {NO, 5, 0, YES}, {NO, 5, 1, YES}, {NO, 6, 0, NO}, {NO, 1, 2, NO},
        {YES, 1, 0, YES}, {YES, 4, 0, YES}, {YES, 5, 0, NO}, {YES, 6, 0, NO}, {YES, 0, 1, NO}, {YES, 1, 1, NO}};
    for (uint32_t i = 0; i < sizeof stores / sizeof *stores; i++) {
        uint8_t *record = tail(0x48), *at = record + (stores[i].stencil ? 0x28 : 0);
        w32(at, stores[i].stencil ? STENCIL : FLAT), w16(at + 22, stores[i].store), w16(at + 24, stores[i].options);
        NotedPasses *noted_cb = [NotedPasses new];
        id e = [r beginPass:(Rec){record, 0x48} task:TASK commandBuffer:(id)noted_cb];
        CHECK((e != nil) == stores[i].ok && (noted_cb->pass != nil) == stores[i].ok, "%s store action %u with options %u: %s", stores[i].stencil ? "stencil" : "depth",
              stores[i].store, stores[i].options, e ? "taken" : "refused");
    }
    [r->tasks removeAllObjects];
    puts("render passes: ok");
}

/* ---- descriptions Metal ends the process on ---- */

static id texture_from(HvReplay *r, const uint8_t *description) {
    uint8_t *p = at_page(P_RECORDS) + 0x800;
    memset(p, 0, 256);
    w32(p, 1), w32(p + 4, 36), memcpy(p + 12, description, 24);
    HvObject *o = [HvObject new];
    [r makeLinearTexture:o at:(uint64_t)(p - mem) size:36 task:TASK];
    return o->object;
}

static void test_descriptions(HvReplay *r) {
    /* type and flags, usage, format, width, height, depth, levels, samples, slices */
    static const struct { uint8_t type, usage; uint16_t format; uint32_t w, h, d; uint16_t levels, samples, slices; BOOL ok; } textures[] = {
        {2, 1, 80, 16, 16, 1, 1, 1, 1, YES}, {2 | 0x10, 5, 80, 16, 16, 1, 5, 1, 1, YES}, {3, 1, 10, 16, 16, 1, 1, 1, 7, YES}, {5, 1, 115, 16, 16, 1, 1, 1, 1, YES},
        {7, 1, 80, 16, 16, 16, 1, 1, 1, YES}, {4, 4, 80, 16, 16, 1, 1, 4, 1, YES}, {2, 5, 252, 16, 16, 1, 1, 1, 1, YES}, {0, 1, 80, 16, 1, 1, 1, 1, 1, YES},
        {2, 1, 0, 16, 16, 1, 1, 1, 1, NO}, {2, 1, 2, 16, 16, 1, 1, 1, 1, NO}, {2, 1, 255, 16, 16, 1, 1, 1, 1, NO}, {2, 1, 999, 16, 16, 1, 1, 1, 1, NO}, {2, 1, 0xffff, 16, 16, 1, 1, 1, 1, NO},
        {2, 0x41, 80, 16, 16, 1, 1, 1, 1, NO}, {2, 0x21, 80, 16, 16, 1, 1, 1, 1, NO}, {2, 1, 80, 16, 16, 1, 1, 4, 1, NO}, {2, 1, 80, 16, 16, 1, 1, 0, 1, NO},
        {4, 4, 80, 16, 16, 1, 1, 1, 1, NO}, {4, 4, 80, 16, 16, 1, 1, 3, 1, NO}, {4, 4, 80, 16, 16, 1, 2, 4, 1, NO}, {4, 4, 240, 16, 16, 1, 1, 4, 1, NO},
        {0, 1, 80, 16, 1, 1, 2, 1, 1, NO}, {0, 1, 252, 16, 1, 1, 1, 1, 1, NO}, {9, 1, 252, 16, 1, 1, 1, 1, 1, NO}, {7, 1, 252, 16, 16, 4, 1, 1, 1, NO}, {2, 1, 240, 15, 16, 1, 1, 1, 1, NO},
        {15, 1, 80, 16, 16, 1, 1, 1, 1, NO}};
    for (uint32_t i = 0; i < sizeof textures / sizeof *textures; i++) {
        uint8_t d[24] = {textures[i].type, textures[i].usage};
        w16(d + 2, textures[i].format), w32(d + 4, textures[i].w), w32(d + 8, textures[i].h), w32(d + 12, textures[i].d);
        w16(d + 16, textures[i].levels), w16(d + 18, textures[i].samples), w16(d + 20, textures[i].slices);
        CHECK((texture_from(r, d) != nil) == textures[i].ok, "texture %u, type %u of format %u", i, textures[i].type, textures[i].format);
        uint8_t *p = tail(0x2c); /* the same asked for its size in a heap */
        memcpy(p, d, 24);
        [r info:451 rec:(Rec){p, 0x2c} task:TASK];
    }

    /* Views of a 16x16 BGRA8 array of 12 slices and 2 levels: format, type, levels, slices */
    enum { PARENT = 50, VIEW = 51 };
    MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:16 height:16 mipmapped:NO];
    t.textureType = MTLTextureType2DArray, t.arrayLength = 12, t.mipmapLevelCount = 2, t.storageMode = MTLStorageModePrivate;
    t.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    put_object(r, PARENT, [r->device newTextureWithDescriptor:t]);
    static const struct { uint16_t format, type; uint64_t level, levels, slice, slices; BOOL ok; } views[] = {
        {80, 3, 0, 2, 0, 12, YES}, {81, 2, 1, 1, 11, 1, YES}, {70, 5, 0, 1, 6, 6, YES}, {55, 3, 0, 1, 3, 4, YES},
        {0, 3, 0, 1, 0, 1, NO}, {115, 3, 0, 1, 0, 1, NO}, {10, 2, 0, 1, 0, 1, NO}, {130, 2, 0, 1, 0, 1, NO}, {999, 2, 0, 1, 0, 1, NO}, {252, 2, 0, 1, 0, 1, NO},
        {80, 4, 0, 1, 0, 1, NO}, {80, 7, 0, 1, 0, 1, NO}, {80, 0, 0, 1, 0, 1, NO}, {80, 77, 0, 1, 0, 1, NO},
        {80, 2, 0, 0, 0, 1, NO}, {80, 2, 2, 1, 0, 1, NO}, {80, 2, 0, 3, 0, 1, NO}, {80, 2, 1, ~0ull, 0, 1, NO}, {80, 2, ~0ull, 2, 0, 1, NO},
        {80, 2, 0, 1, 0, 0, NO}, {80, 2, 0, 1, 12, 1, NO}, {80, 2, 0, 1, 0, 2, NO}, {80, 5, 0, 1, 0, 5, NO}, {80, 5, 0, 1, 7, 6, NO}, {80, 6, 0, 1, 0, 7, NO}, {80, 3, 0, 1, ~0ull, 2, NO}};
    for (uint32_t i = 0; i < sizeof views / sizeof *views; i++) {
        uint8_t *p = at_page(P_RECORDS) + 0x800;
        memset(p, 0, 256);
        w32(p, 8), w32(p + 4, 36), w32(p + 8, VIEW), w32(p + 12, PARENT), w16(p + 16, views[i].format), w16(p + 18, views[i].type);
        w64(p + 20, views[i].level), w64(p + 28, views[i].levels), w64(p + 36, views[i].slice), w64(p + 44, views[i].slices);
        HvObject *o = [HvObject new];
        [r makeLinearTexture:o at:(uint64_t)(p - mem) size:88 task:TASK];
        CHECK((o->object != nil) == views[i].ok, "view %u, format %u as type %u", i, views[i].format, views[i].type);
        if (views[i].ok || views[i].level || views[i].slice) continue;
        w32(p, 7); /* in another format only */
        o = [HvObject new];
        [r makeLinearTexture:o at:(uint64_t)(p - mem) size:88 task:TASK];
        CHECK((o->object != nil) == (views[i].format == 80), "view %u in format %u", i, views[i].format);
    }

    /* Samplers: bits, the least and the greatest level */
    const uint64_t plain = 1ull << 26 | 1u << 31 | 1ull << 32;
    const struct { uint64_t bits; float lo, hi; BOOL ok; } samplers[] = {
        {plain, 0, 32, YES}, {plain | 5 | 2 << 24, 0, 32, YES}, {plain | 15ull << 26, 0, 32, YES}, {(plain & ~(1ull << 26)) | 16ull << 26, 0, 32, YES}, {plain | 0x44400, 0, 32, YES},
        {plain | 3, 0, 32, NO}, {plain | 3 << 2, 0, 32, NO}, {plain | 3 << 24, 0, 32, NO}, {plain | 15 << 8, 0, 32, NO}, {plain | 15 << 12, 0, 32, NO}, {plain | 15 << 16, 0, 32, NO},
        {plain | 15 << 20, 0, 32, NO}, {plain | 31ull << 26, 0, 32, NO}, {plain, NAN, 32, NO}, {plain, 0, NAN, NO}};
    for (uint32_t i = 0; i < sizeof samplers / sizeof *samplers; i++) {
        uint8_t *p = at_page(P_RECORDS) + 0x800;
        memset(p, 0, 256);
        w32(p, 3), w32(p + 4, 28), w64(p + 12, samplers[i].bits), memcpy(p + 20, &samplers[i].lo, 4), memcpy(p + 24, &samplers[i].hi, 4);
        CHECK(([r makeSerialized:(uint64_t)(p - mem) length:28 task:TASK] != nil) == samplers[i].ok, "sampler %u", i);
    }

    /* On a buffer: format, type, levels, bytes in a row */
    static const struct { uint16_t format, type; uint32_t levels; uint64_t row; BOOL ok; } rows[] = {
        {80, 2, 1, 256, YES}, {554, 2, 1, 256, YES}, {552, 2, 1, 512, YES}, {240, 2, 1, 256, YES},
        {554, 2, 1, 128, NO}, {552, 2, 1, 256, NO}, {130, 2, 1, 256, NO}, {252, 2, 1, 256, NO}, {550, 2, 1, 256, NO}, {542, 2, 1, 256, NO}, {0, 2, 1, 256, NO},
        {80, 2, 2, 256, NO}, {80, 3, 1, 256, NO}, {80, 5, 1, 256, NO}};
    for (uint32_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        t = [MTLTextureDescriptor new];
        t.pixelFormat = (MTLPixelFormat)rows[i].format, t.textureType = (MTLTextureType)rows[i].type, t.width = t.height = 64, t.mipmapLevelCount = rows[i].levels;
        CHECK(linear_texture_fits(r->device, t, 0, rows[i].row, 1 << 20) == rows[i].ok, "format %u as type %u on rows of %llu", rows[i].format, rows[i].type, rows[i].row);
    }

    /* On an IOSurface of 64x64 BGRA pixels: format, type, width, height, plane */
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{(__bridge id)kIOSurfaceWidth: @64, (__bridge id)kIOSurfaceHeight: @64, (__bridge id)kIOSurfaceBytesPerElement: @4,
                                                                (__bridge id)kIOSurfaceBytesPerRow: @256, (__bridge id)kIOSurfacePixelFormat: @(0x42475241)});
    CHECK(s, "no IOSurface");
    static const struct { uint16_t format, type; uint32_t w, h, plane; BOOL ok; } planes[] = {{80, 2, 64, 64, 0, YES}, {115, 2, 32, 64, 0, YES}, {542, 2, 64, 64, 0, YES},
        {80, 2, 64, 65, 0, NO}, {80, 2, 65, 64, 0, NO}, {115, 2, 64, 64, 0, NO}, {80, 2, 64, 64, 1, NO}, {80, 3, 64, 64, 0, NO}, {252, 2, 64, 64, 0, NO}, {130, 2, 64, 64, 0, NO}};
    for (uint32_t i = 0; i < sizeof planes / sizeof *planes; i++) {
        t = [MTLTextureDescriptor new];
        t.pixelFormat = (MTLPixelFormat)planes[i].format, t.textureType = (MTLTextureType)planes[i].type, t.width = planes[i].w, t.height = planes[i].h;
        CHECK(iosurface_fits(r->device, s, planes[i].plane, t) == planes[i].ok, "surface texture %u", i);
    }
    CFRelease(s);
    [r->tasks removeAllObjects];
    puts("descriptions: ok");
}

/* ---- objects made from others ---- */

static uint32_t links_from(HvObject *o) {
    uint32_t n = 0;
    while (o && n < 10000) o = o->parent, n++;
    return n;
}

static void test_links(HvReplay *r) {
    enum { FIRST = 100, COUNT = 1000 };
    uint8_t *records = at_page(P_DATA);
    memset(records, 0, 8 * PAGE);
    /* A buffer in the heap that is itself, and two in one another */
    static const uint32_t heaps[] = {FIRST, FIRST + 2, FIRST + 1};
    for (uint32_t i = 0; i < 3; i++) {
        w32(records + i * 32, heaps[i]), w64(records + i * 32 + 12, 256);
        list_entry(FIRST + i, 14, 20, (uint64_t)(records + i * 32 - mem));
    }
    for (uint32_t i = 0; i < 3; i++) CHECK(links_from([r object:FIRST + i task:TASK]) < 10, "object %u is made from itself", i);
    [r->tasks removeAllObjects];
    /* The same for a texture in a heap, and for a view */
    for (int k = 0; k < 2; k++) {
        memset(records, 0, 128);
        w32(records, k ? 7 : 0x15), w32(records + 4, 64), w32(records + 8, FIRST), w32(records + 12, FIRST);
        if (k) w16(records + 16, 80);
        else image(records + 16, 4, 4);
        list_entry(FIRST, OBJ_LINEAR_TEXTURE, 88, (uint64_t)(records - mem));
        CHECK(links_from([r object:FIRST task:TASK]) < 10, "texture %d is made from itself", k);
        [r->tasks removeAllObjects];
    }
    /* Views, each of the one after it, made from the first on and from the last on */
    for (uint32_t i = 0; i < COUNT; i++) {
        uint8_t *p = records + i * 88;
        w32(p, i == COUNT - 1 ? 1 : 7), w32(p + 4, 36), w32(p + 8, FIRST + i);
        if (i == COUNT - 1) image(p + 12, 4, 4);
        else w32(p + 12, FIRST + i + 1), w16(p + 16, 80);
        list_entry(FIRST + i, OBJ_LINEAR_TEXTURE, 88, (uint64_t)(p - mem));
    }
    HvObject *head = [r object:FIRST task:TASK];
    CHECK(head && !head->object && [r->tasks[@(TASK)] count] < 100, "%lu objects made for one", (unsigned long)[r->tasks[@(TASK)] count]);
    [r->tasks removeAllObjects];
    for (uint32_t i = COUNT; i-- > 0;) {
        HvObject *o = [r object:FIRST + i task:TASK];
        uint32_t above = COUNT - 1 - i;
        CHECK(links_from(o) < 100, "a view %u links from its texture", links_from(o));
        CHECK(above > 8 || o->object, "no view %u links from its texture", above);
    }
    CHECK(!r->making_depth, "objects still being made");
    [r->tasks removeAllObjects];
    puts("links: ok");
}

/* ---- failures ---- */

/* A command buffer that the GPU's driver refuses, as it does each one for a while after some that failed */
@interface RefusedCommands : NSObject {
@public
    MTLCommandBufferHandler done;
}
@end
@implementation RefusedCommands
- (void)addCompletedHandler:(MTLCommandBufferHandler)handler { done = handler; }
- (void)commit { done((id)self); }
- (NSError *)error { return [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorAccessRevoked userInfo:@{NSLocalizedDescriptionKey: @"Ignored (a test)"}]; }
@end

/* Each one refused gives its stamp back, and leaves nothing in flight; the next is as any other */
static void test_refused(HvReplay *r) {
    hv_pvg_metal_quiesce((__bridge HvPvgMetal *)r);
    id<MTLCommandBuffer> last = r->last_cb;
    uint64_t failed = r->failed;
    stamps = 0;
    for (uint32_t i = 1; i <= 1000; i++) @autoreleasepool {
        [r commit:(id)[RefusedCommands new] channel:0 stamp:i complete:YES];
        CHECK(stamps == i && last_stamp == i && !atomic_load(&r->inflight), "%u stamps after %u refused, %d in flight", stamps, i, atomic_load(&r->inflight));
    }
    CHECK(r->failed == failed + 1000, "%llu failures counted", r->failed - failed);
    r->last_cb = last;
    [r finishChannel:0 stamp:1001];
    [r commit:[r->queue commandBuffer] channel:0 stamp:1002 complete:YES];
    hv_pvg_metal_quiesce((__bridge HvPvgMetal *)r);
    CHECK(stamps == 1002 && last_stamp == 1002 && !atomic_load(&r->inflight), "%u stamps in all", stamps);
    puts("refused command buffers: ok");
}

/* An object taken for a texture that answers nothing a texture is asked: each question is an exception */
@interface NoTexture : NSObject
@end
@implementation NoTexture
- (BOOL)conformsToProtocol:(Protocol *)p { return p == @protocol(MTLTexture) || protocol_isEqual(p, @protocol(MTLTexture)); }
@end

/* More execs that fail than the queue has command buffers. One left uncommitted by each would stop the queue for good. */
static void test_failures(HvReplay *r) {
    enum { FENCE = 60, NONE = 61, VIEW = 62, ANSWER = 63, SEGMENT = P_RECORDS * PAGE + 0xc00 };
    if (!shares_pages) { puts("failures: skipped, this device makes no buffer over guest pages"); return; }
    uint8_t *region, *p = mem + SEGMENT;
    framed_buffer(r, ANSWER, &region);
    put_object(r, FENCE, [r->device newFence]);
    HvObject *none = put_object(r, NONE, [NoTexture new]);
    none->guest_backed = YES, none->vpage = P_DATA, none->length = PAGE, none->tex_layout = calloc(1, 36);
    /* A view of the fence: {7, size, ref, parent, format} */
    uint8_t *view = at_page(P_RECORDS) + 0xe00;
    memset(view, 0, 128), w32(view, 7), w32(view + 8, VIEW), w32(view + 12, FENCE), w16(view + 16, 80);
    list_entry(VIEW, OBJ_LINEAR_TEXTURE, 88, (uint64_t)(view - mem));
    /* Questions: a buffer's address of the fence, a texture's id of the object that has none */
    memset(p, 0, 128), w32(p, 48), w32(p + 4, 4);
    w32(p + 8, 461), w32(p + 12, 24), w32(p + 16, FENCE), w32(p + 20, ANSWER);
    w32(p + 32, 462), w32(p + 36, 24), w32(p + 40, NONE), w32(p + 44, ANSWER);
    for (int i = 0; i < 70; i++) @autoreleasepool {
        uint32_t a[11] = {TASK, 2, 1, VIEW, 2, NONE, 4};
        uint64_t segment[2] = {SEGMENT, 56};
        memcpy(a + 7, segment, sizeof segment);
        none->host_valid = none->guest_stale = NO;
        [r->tasks[@(TASK)] removeObjectForKey:@(VIEW)];
        BOOL committed = NO;
        @try {
            committed = [r exec:a length:sizeof a channel:0 stamp:0];
            none->host_valid = YES;
            uint32_t back[3] = {TASK, 1, NONE};
            [r synchronize:back length:sizeof back];
        } @catch (NSException *x) {
            CHECK(0, "exec %d: %s", i, x.reason.UTF8String);
        }
        CHECK(committed, "exec %d not committed", i);
    }
    none->host_valid = none->guest_stale = YES;
    hv_pvg_metal_quiesce((__bridge HvPvgMetal *)r);
    CHECK(!atomic_load(&r->inflight), "%d command buffers in flight", atomic_load(&r->inflight));
    CHECK(untouched(region, 3 * PAGE), "an answer about the wrong object");
    [r->tasks removeAllObjects];
    vm_deallocate(mach_task_self(), (vm_address_t)region, PAGE);
    vm_deallocate(mach_task_self(), (vm_address_t)region + 2 * PAGE, PAGE);
    puts("failures: ok");
}

/* ---- the frame for the app ---- */

static _Atomic int reading;
static unsigned frames_read;
static void *read_frames(void *arg) {
    while (atomic_load(&reading)) @autoreleasepool {
        const uint8_t *pixels;
        uint32_t w = 0, h = 0;
        if (hv_pvg_metal_frame(arg, &pixels, &w, &h)) continue;
        size_t bytes = (size_t)w * h * 4;
        CHECK(malloc_size(pixels) >= bytes, "%ux%u told for a frame of %zu bytes", w, h, malloc_size(pixels));
        volatile uint8_t last = pixels[bytes - 1];
        (void)last;
        frames_read++;
    }
    return NULL;
}
static size_t in_use(void) {
    malloc_statistics_t s;
    malloc_zone_statistics(NULL, &s);
    return s.size_in_use;
}

static void test_frames(HvReplay *r) {
    HvPvgMetal *m = (__bridge HvPvgMetal *)r;
    describe(0, 2048 * 4 * 1024, 0, 2048, 1024, 2048 * 4, 'BGRA');
    describe(1, 1024 * 4 * 1024, 0, 1024, 1024, 1024 * 4, 'BGRA');
    @autoreleasepool {
        const uint8_t *pixels;
        uint32_t w, h;
        show(r, 0);
        CHECK(!hv_pvg_metal_frame(m, &pixels, &w, &h) && w == 2048 && h == 1024, "not shown");
        for (int i = 0; i < 4; i++) show(r, 1 - i % 2);
        CHECK(malloc_size(pixels) >= (size_t)w * h * 4, "a frame gone while its reader has it");
    }
    size_t before = in_use();
    pthread_t reader;
    atomic_store(&reading, 1);
    CHECK(!pthread_create(&reader, NULL, read_frames, m), "no thread");
    for (int i = 0; i < 60; i++) @autoreleasepool { show(r, i % 2); }
    atomic_store(&reading, 0);
    pthread_join(reader, NULL);
    /* All sixty kept would be 360 MB. */
    size_t after = in_use();
    CHECK(after < before + (64u << 20), "%zu MB more in use after frames of two sizes in turn", (after - before) >> 20);
    [r->surfaces removeAllObjects];
    printf("frames: ok, %u read\n", frames_read);
}

/* The colour probe's look at a gamma table: no more of it than the swap said there is. */
static void test_short_gamma(HvReplay *r) {
    for (uint32_t n = 1; n <= 97; n += 8) {
        cp.g_len = n;
        cp_gamma_analyze(tail(n), "test", 0, "test");
    }
    cp.g_len = 0;
    puts("short gamma tables: ok");
}

/* What is queued for the worker is counted until it is done with. */
static void test_queued(HvReplay *r) {
    HvPvgMetal *m = (__bridge HvPvgMetal *)r;
    dispatch_sync(r->worker, ^{});
    CHECK(!hv_pvg_metal_queued(m), "%llu bytes with nothing queued", hv_pvg_metal_queued(m));
    dispatch_suspend(r->worker);
    uint32_t *cmd = calloc(1, 4096);
    CHECK(cmd, "no memory");
    cmd[0] = 0x3f, cmd[1] = 4096;
    hv_pvg_metal_submit(m, r->lite, 0, cmd, 4096);
    uint64_t one = hv_pvg_metal_queued(m);
    hv_pvg_metal_unmap(m, 15);
    uint64_t two = hv_pvg_metal_queued(m);
    dispatch_resume(r->worker);
    CHECK(one >= 4096 && two > one, "%llu bytes, then %llu", one, two);
    dispatch_sync(r->worker, ^{});
    CHECK(!hv_pvg_metal_queued(m), "%llu bytes when all is done", hv_pvg_metal_queued(m));
    /* A command still queued when the device goes is not carried out */
    for (int stopping = 0; stopping < 2; stopping++) {
        CHECK(cmd = calloc(1, 64), "no memory");
        cmd[0] = 1, cmd[1] = 64;
        commands_run = 0;
        atomic_store(&r->stopping, stopping);
        hv_pvg_metal_submit(m, r->lite, 0, cmd, 64);
        dispatch_sync(r->worker, ^{});
        CHECK(commands_run == (stopping ? 0u : 1u) && !hv_pvg_metal_queued(m), "%u commands run", commands_run);
    }
    atomic_store(&r->stopping, 0);
    puts("queued bytes: ok");
}

int main(void) {
    alarm(300);
    setenv("HV_PVG_ARCHIVE", "0", 1); /* no files of saved pipelines */
    vm_address_t at = 0;
    CHECK(vm_allocate(mach_task_self(), &at, (size_t)PAGES * PAGE, VM_FLAGS_ANYWHERE) == KERN_SUCCESS, "no memory");
    mem = (uint8_t *)at;
    HvPvgMetal *m = hv_pvg_metal_create((HvPvgLite *)mem); /* only passed on to the functions above */
    if (!m) {
        puts("graphics bounds: skipped, no Metal device here that can replay a guest's work");
        return 0;
    }
    @autoreleasepool {
        HvReplay *r = (__bridge HvReplay *)m;
        shares_pages = [r->device newBufferWithBytesNoCopy:mem length:PAGE options:MTLResourceStorageModeShared deallocator:nil] != nil;
        void (*const tests[])(HvReplay *) = {test_short_records, test_short_pass, test_serialized, test_texture_record, test_object_lengths, test_info_offsets,
                                             test_info_mapping, test_paging, test_copies, test_surface_sizes, test_texture_sides, test_formats, test_other_gpus, test_other_uses, test_other_records, test_other_states, test_display_textures, test_kinds, test_draws, test_pipelines, test_continued, test_places, test_passes, test_descriptions,
                                             test_links, test_failures, test_refused, test_frames, test_short_gamma, test_queued};
        for (uint32_t i = 0; i < sizeof tests / sizeof *tests; i++) @autoreleasepool { tests[i](r); }
    }
    hv_pvg_metal_destroy(m);
    puts("graphics bounds: ok");
    return 0;
}

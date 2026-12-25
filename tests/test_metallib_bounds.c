/* devices/metallib.c on built libraries: one it relabels in full, and ones whose offsets, counts and ids do not fit the
   file. Each library ends where a page without access begins, so a read past it faults. */
#include "metallib.h"

#include <CommonCrypto/CommonDigest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- a bitstream writer ---- */

typedef struct { uint8_t p[65536]; size_t pos; } Out;
static Out bs; /* the function's bitcode */

static void put(uint64_t v, unsigned n) {
    if (bs.pos + n > sizeof bs.p * 8) { fprintf(stderr, "the test's bitcode does not fit\n"); exit(1); }
    for (unsigned i = 0; i < n; i++, bs.pos++)
        if (v >> i & 1) bs.p[bs.pos >> 3] |= (uint8_t)(1u << (bs.pos & 7));
}
static void vbr(uint64_t v, unsigned n) {
    uint64_t more = 1ull << (n - 1);
    for (; v >= more; v >>= n - 1) put((v & (more - 1)) | more, n);
    put(v, n);
}
static void align32(void) { while (bs.pos & 31) put(0, 1); }

enum { W = 4 }; /* the abbreviation id width inside every block here */
enum { BLOCKINFO = 0, MODULE = 8, CONSTANTS = 11, METADATA = 15, TYPES = 17 };

/* Enters a block from one with ids of width bits; returns where its length goes. */
static size_t enter(unsigned width, unsigned id) {
    put(1, width), vbr(id, 8), vbr(W, 4), align32();
    size_t at = bs.pos;
    put(0, 32);
    return at;
}
static void leave(size_t at) {
    put(0, W), align32();
    uint32_t words = (uint32_t)((bs.pos - at - 32) / 32);
    for (unsigned i = 0; i < 4; i++) bs.p[at / 8 + i] = (uint8_t)(words >> (8 * i));
}
static void record(uint64_t code, const uint64_t *op, unsigned n) {
    put(3, W), vbr(code, 6), vbr(n, 6);
    for (unsigned i = 0; i < n; i++) vbr(op[i], 6);
}
#define REC(code, ...) do { const uint64_t op_[] = { __VA_ARGS__ }; record(code, op_, sizeof op_ / sizeof *op_); } while (0)
static void text(uint64_t code, const char *s) {
    uint64_t op[64];
    unsigned n = (unsigned)strlen(s);
    for (unsigned i = 0; i < n; i++) op[i] = (uint8_t)s[i];
    record(code, op, n);
}

static size_t begin_module(void) {
    memset(&bs, 0, sizeof bs);
    put(0xdec04342, 32); /* "BC" C0 DE */
    return enter(2, MODULE);
}

/* The metadata block's abbreviation 4, STRINGS as LLVM writes it: {literal 35, VBR6 count, VBR6 offset, blob}. */
static void define_strings(void) {
    put(2, W), vbr(4, 5);
    put(1, 1), vbr(35, 8);
    put(0, 1), put(2, 3), vbr(6, 5);
    put(0, 1), put(2, 3), vbr(6, 5);
    put(0, 1), put(5, 3);
}
static void strings(uint64_t count, unsigned blob) {
    put(4, W), vbr(count, 6), vbr(blob, 6), vbr(blob, 6), align32();
    for (unsigned i = 0; i < blob; i++) put(0, 8);
    align32();
}

/* ---- a library around it ---- */

enum { LIST = 88, ENTRY = 104, HASH_AT = LIST + 4 + 4 + 6, CODE = LIST + 4 + ENTRY };
static void le(uint8_t *p, uint64_t v, unsigned bytes) { for (unsigned i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i)); }

static void header(uint8_t *p, size_t len, uint64_t list, uint64_t list_size, uint64_t code, uint64_t code_size) {
    memset(p, 0, 88);
    memcpy(p, "MTLB", 4);
    le(p + 4, 0x8001, 2), le(p + 6, 2, 2), le(p + 8, 8, 2), p[11] = 0x81, le(p + 12, 15, 2);
    le(p + 16, len, 8), le(p + 24, list, 8), le(p + 32, list_size, 8), le(p + 72, code, 8), le(p + 80, code_size, 8);
}
enum { HEADER_CHANGES = 4, VERS_CHANGES = 2 }; /* platform, file version, OS, OS version; AIR and Metal versions */

static uint8_t *tag(uint8_t *p, const char *name, unsigned n) {
    memcpy(p, name, 4), le(p + 4, n, 2);
    return p + 6;
}

/* len bytes that end at a page without access. */
static uint8_t *guarded(size_t len) {
    size_t page = (size_t)getpagesize(), size = (len + page - 1) / page * page;
    uint8_t *p = mmap(NULL, size + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED || mprotect(p + size, page, PROT_NONE)) { perror("mmap"); exit(1); }
    return p + size - len; /* kept until the test ends */
}

/* A library of count functions that all name the built bitcode, every other one without its last cut bytes. */
static uint8_t *library_of(unsigned count, size_t cut, size_t *len) {
    size_t n = bs.pos / 8, code = LIST + 4 + (size_t)count * ENTRY;
    *len = code + n;
    uint8_t *lib = guarded(*len);
    header(lib, *len, LIST, (uint64_t)count * ENTRY, code, n);
    le(lib + LIST, count, 4);
    for (unsigned k = 0; k < count; k++) {
        uint8_t *p = lib + LIST + 4 + (size_t)k * ENTRY;
        le(p, ENTRY, 4), p += 4;
        p = tag(p, "HASH", 32), memset(p, 0, 32), p += 32;
        p = tag(p, "MDSZ", 8), le(p, k & 1 ? n - cut : n, 8), p += 8;
        p = tag(p, "OFFT", 24), memset(p, 0, 24), p += 24;
        p = tag(p, "VERS", 8), le(p, 2, 2), le(p + 2, 7, 2), le(p + 4, 3, 2), le(p + 6, 2, 2), p += 8;
        memcpy(p, "ENDT", 4);
    }
    memcpy(lib + code, bs.p, n);
    return lib;
}
static uint8_t *library(size_t *len) { return library_of(1, 0, len); }

/* Relabels the built bitcode's library. Every one here has changes in the header and the version tag. */
static int relabel(int stage, const char **why) {
    size_t len;
    uint8_t *lib = library(&len);
    return hv_metallib_relabel(lib, len, stage, why);
}
static void check_unreadable(const char *what) {
    const char *why = NULL;
    printf("  %s\n", what);
    fflush(stdout);
    CHECK(relabel(2, &why) == HEADER_CHANGES + VERS_CHANGES);
    CHECK(why && !strcmp(why, "the module could not be read"));
}

/* ---- the tests ---- */

/* A module as Metal's compiler writes one, as far as it is read, with a string count that just fits its blob. */
static void build_whole(void) {
    size_t mod = begin_module();
    size_t info = enter(W, BLOCKINFO);
    REC(1, CONSTANTS); /* SETBID, then its abbreviation 4: an integer {literal 4, VBR6, fixed 0} */
    put(2, W), vbr(3, 5);
    put(1, 1), vbr(4, 8);
    put(0, 1), put(2, 3), vbr(6, 5);
    put(0, 1), put(1, 3), vbr(0, 5);
    leave(info);
    text(2, "air64_v27-apple-macosx15.0.0");
    size_t types = enter(W, TYPES);
    REC(1, 2);
    REC(7, 32);        /* type 0: i32 */
    record(16, NULL, 0); /* type 1: metadata */
    leave(types);
    size_t consts = enter(W, CONSTANTS);
    REC(1, 0);
    static const uint64_t numbers[] = { 2, 7, 0, 3, 6, 1 }; /* values 0 to 5 */
    for (unsigned i = 0; i < 6; i++) put(4, W), vbr(numbers[i] << 1, 6);
    leave(consts);
    size_t meta = enter(W, METADATA);
    define_strings();
    strings(4, 3);                                  /* ids 0 to 3: four 6-bit lengths fill three bytes */
    for (uint64_t i = 0; i < 6; i++) REC(2, 0, i);  /* ids 4 to 9: the constants */
    REC(3, 5, 6, 7);                                /* id 10: {2, 7, 0}; operands are ids + 1 */
    REC(3, 1, 8, 5, 7);                             /* id 11: {a string, 3, 2, 0} */
    text(4, "air.version");
    REC(10, 10);
    text(4, "air.language_version");
    REC(10, 11);
    leave(meta);
    leave(mod);
}
static void test_whole(void) {
    printf("a whole library is relabelled\n");
    build_whole();
    for (int stage = 2; stage <= 3; stage++) {
        size_t len;
        const char *why = NULL;
        uint8_t *lib = library(&len), hash[32];
        /* The triple; at stage 3 also AIR 2.7 to 2.6 and Metal 3.2 to 3.1. */
        int want = HEADER_CHANGES + VERS_CHANGES + 1 + (stage == 3 ? 2 : 0);
        CHECK(hv_metallib_relabel(lib, len, stage, &why) == want);
        CHECK(why == NULL);
        CHECK(memcmp(lib + CODE, bs.p, len - CODE) != 0);
        CC_SHA256(lib + CODE, (CC_LONG)(len - CODE), hash);
        CHECK(!memcmp(lib + HASH_AT, hash, 32));
        CHECK(hv_metallib_relabel(lib, len, stage, &why) == 0); /* it now says what was wanted */
        CHECK(why == NULL);
    }
}

/* As Core Image's libraries are: one module that every function names. */
static void test_shared_module(void) {
    printf("functions that share a module\n");
    fflush(stdout);
    enum { COUNT = 100 };
    build_whole();
    size_t len, n = bs.pos / 8;
    const char *why = NULL;
    uint8_t *lib = library_of(COUNT, 0, &len), hash[32];
    CHECK(hv_metallib_relabel(lib, len, 2, &why) == HEADER_CHANGES + COUNT * VERS_CHANGES + 1);
    CHECK(why == NULL);
    CC_SHA256(lib + len - n, (CC_LONG)n, hash);
    int right = 0;
    for (unsigned k = 0; k < COUNT; k++) right += !memcmp(lib + HASH_AT + (size_t)k * ENTRY, hash, 32);
    CHECK(right == COUNT);
}

/* Functions whose modules overlap without being the same are read only up to a multiple of the bitcode's size. */
static void test_overlapping_modules(void) {
    printf("functions whose modules overlap\n");
    fflush(stdout);
    build_whole();
    for (unsigned i = 0; i < 2; i++) put(0, 32); /* after the module, so that it is whole without them */
    for (unsigned count = 2; count <= 100; count += 98) {
        size_t len;
        const char *why = NULL;
        uint8_t *lib = library_of(count, 4, &len);
        CHECK(hv_metallib_relabel(lib, len, 2, &why) == HEADER_CHANGES + (int)count * VERS_CHANGES + 1);
        if (count == 2) CHECK(why == NULL);
        else CHECK(why && !strcmp(why, "the functions' bitcode overlaps"));
    }
}

static void test_function_list(void) {
    printf("a function list at the end of the file\n");
    fflush(stdout);
    for (uint64_t list = 84; list <= 88; list++) {
        for (int big = 0; big <= 1; big++) {
            uint8_t *lib = guarded(88);
            header(lib, 88, list, big ? 0x1000 : 0, 0, 0);
            CHECK(hv_metallib_relabel(lib, 88, 2, NULL) == HEADER_CHANGES);
        }
    }
}

static void build_strings(int entry_first, unsigned blob, uint64_t count) {
    size_t mod = begin_module(), meta = enter(W, METADATA);
    define_strings();
    if (entry_first) REC(2, 0, 0);
    strings(count, blob);
    for (unsigned i = 0; i < 100; i++) REC(3, 1, 2, 3, 4);
    leave(meta);
    leave(mod);
}
static void test_string_count(void) {
    printf("a string count larger than its blob\n");
    build_strings(0, 3, 5);
    check_unreadable("one too many");
    build_strings(0, 0, 1);
    check_unreadable("no blob");
    build_strings(0, 3, 1ull << 58);
    check_unreadable("2^58");
    build_strings(1, 3, ~0ull);
    check_unreadable("2^64 - 1 after an entry");
    build_strings(0, 3, 0x1111111111111112);
    check_unreadable("0x1111111111111112");
    build_strings(0, 3, 1ull << 61);
    check_unreadable("2^61");
    build_strings(0, 3, (1ull << 63) + 1);
    check_unreadable("2^63 + 1");
}

static void test_version_nodes(void) {
    printf("version nodes that name no metadata\n");
    fflush(stdout);
    static const char *const names[] = { "air.version", "air.language_version" };
    static const uint64_t ids[] = { 1, 1ull << 32, 1ull << 40, ~0ull >> 1 };
    for (unsigned k = 0; k < 2; k++) {
        for (unsigned i = 0; i < sizeof ids / sizeof *ids; i++) {
            size_t mod = begin_module(), meta = enter(W, METADATA);
            text(4, names[k]);
            REC(10, ids[i]);
            leave(meta);
            leave(mod);
            const char *why = NULL;
            CHECK(relabel(2, &why) == HEADER_CHANGES + VERS_CHANGES);
            CHECK(why == NULL);
            CHECK(relabel(3, &why) == HEADER_CHANGES + VERS_CHANGES);
            CHECK(why && !strcmp(why, "a version node is not one this reads"));
        }
    }
}

static void test_nested_blockinfo(void) {
    printf("nested BLOCKINFO blocks\n");
    begin_module();
    for (unsigned i = 0; i < 4096; i++) enter(W, BLOCKINFO); /* each of length 0, and none ended */
    check_unreadable("4096 deep");
}

static void test_empty_elements(void) {
    printf("an array of elements without bits\n");
    size_t mod = begin_module();
    put(2, W), vbr(3, 5); /* {literal 99, array, fixed 0} */
    put(1, 1), vbr(99, 8);
    put(0, 1), put(3, 3);
    put(0, 1), put(1, 3), vbr(0, 5);
    put(4, W), vbr(1ull << 40, 6);
    leave(mod);
    check_unreadable("2^40 elements");
}

/* ---- libraries Metal can read ---- */

/* A library of two functions, the first with attributes and constants, as Metal's compiler writes one:
   {count}, {size, NAME, TYPE, HASH, MDSZ, OFFT, ENDT} twice, public metadata {size, VATT, VATY, CNST, ENDT} and {size, ENDT},
   private metadata {size, ENDT}, 16 bytes of code. */
enum { EACH = 4 + 8 + 7 + 38 + 14 + 30 + 4, PUBLIC = LIST + 4 + 2 * EACH, VATT = PUBLIC + 4, VATY = VATT + 6 + 6, CNST = VATY + 6 + 3,
       EMPTY = CNST + 6 + 8 + 4, PRIVATE = EMPTY + 8, CODES = PRIVATE + 8, SIZE = CODES + 16,
       NAME_AT = LIST + 4 + 4, TYPE_AT = NAME_AT + 8, SIZE_AT = TYPE_AT + 7 + 38, OFFSETS_AT = SIZE_AT + 14 };
static void listed(uint8_t *lib) {
    header(lib, SIZE, LIST, 2 * EACH, CODES, 16);
    le(lib + 40, PUBLIC, 8), le(lib + 48, PRIVATE - PUBLIC, 8), le(lib + 56, PRIVATE, 8), le(lib + 64, 8, 8);
    le(lib + LIST, 2, 4);
    for (unsigned k = 0; k < 2; k++) {
        uint8_t *p = lib + LIST + 4 + k * EACH;
        le(p, EACH, 4), p += 4;
        p = tag(p, "NAME", 2), memcpy(p, k ? "g" : "f", 2), p += 2;
        p = tag(p, "TYPE", 1), *p++ = (uint8_t)k;
        p = tag(p, "HASH", 32), memset(p, 0, 32), p += 32;
        p = tag(p, "MDSZ", 8), le(p, 16, 8), p += 8;
        p = tag(p, "OFFT", 24), le(p, k ? EMPTY - PUBLIC : 0, 8), le(p + 8, 0, 8), le(p + 16, 0, 8), p += 24;
        memcpy(p, "ENDT", 4);
    }
    le(lib + PUBLIC, EMPTY - PUBLIC, 4);
    memcpy(tag(lib + VATT, "VATT", 6), "\1\0p\0\0\200", 6);
    memcpy(tag(lib + VATY, "VATY", 3), "\1\0\6", 3);
    memcpy(tag(lib + CNST, "CNST", 8), "\1\0K\0\0\0\35\1", 8), memcpy(lib + CNST + 14, "ENDT", 4);
    le(lib + EMPTY, 8, 4), memcpy(lib + EMPTY + 4, "ENDT", 4);
    le(lib + PRIVATE, 8, 4), memcpy(lib + PRIVATE + 4, "ENDT", 4);
    memset(lib + CODES, 0, 16);
}
static void test_lists(void) {
    printf("lists of functions and their metadata\n");
    fflush(stdout);
    uint8_t *lib = guarded(SIZE);
    listed(lib);
    CHECK(hv_metallib_ok(lib, SIZE));
    for (size_t len = 0; len < SIZE; len++) {
        uint8_t *cut = guarded(len);
        memcpy(cut, lib, len);
        CHECK(!hv_metallib_ok(cut, len));
    }
    static const struct { unsigned at, bytes; uint64_t v; int ok; } changes[] = {
        {LIST, 4, 1, 1}, {LIST, 4, 3, 0}, {LIST, 4, 0xffffffff, 0},           /* functions */
        {24, 8, SIZE - 3, 0}, {24, 8, ~0ull, 0}, {32, 8, ~0ull - LIST, 0}, {40, 8, ~0ull - 8, 0}, {48, 8, 7, 0}, {64, 8, 7, 0}, {80, 8, 15, 0},
        {LIST + 4, 4, 7, 0}, {LIST + 4, 4, EACH - 1, 0}, {LIST + 4, 4, 0xffffffff, 0},
        {NAME_AT, 4, 0, 0}, {NAME_AT + 4, 2, 1, 0}, {NAME_AT + 7, 1, 'f', 0}, {NAME_AT + 4, 2, 0xffff, 0},
        {TYPE_AT, 4, 0, 0}, {TYPE_AT + 6, 1, 2, 1}, {TYPE_AT + 6, 1, 3, 0}, {TYPE_AT + 6, 1, 5, 1}, {TYPE_AT + 6, 1, 8, 1}, {TYPE_AT + 6, 1, 9, 0}, {TYPE_AT + 6, 1, 255, 0},
        {SIZE_AT + 6, 8, 17, 0}, {SIZE_AT + 6, 8, ~0ull, 0}, {OFFSETS_AT, 4, 0, 0},
        {OFFSETS_AT + 6, 8, PRIVATE - PUBLIC - 7, 0}, {OFFSETS_AT + 6, 8, ~0ull - 3, 0}, {OFFSETS_AT + 14, 8, 1, 0}, {OFFSETS_AT + 22, 8, 1, 0}, {OFFSETS_AT + 22, 8, ~0ull, 0},
        {VATT, 4, 0, 0}, {VATT + 4, 2, 0xffff, 0}, {VATT + 6, 2, 2, 0}, {VATT + 6, 2, 0, 0}, {VATT + 9, 1, 'q', 0},
        {VATY, 4, 0, 0}, {VATY + 6, 2, 2, 0}, {VATY + 6, 2, 0, 0}, {CNST + 6, 2, 2, 0}, {CNST + 6, 2, 0xffff, 0}, {CNST, 4, 0, 1}, /* a tag not known here */
        {EMPTY + 4, 4, 0, 0}, {PRIVATE + 4, 4, 0, 0}};
    for (unsigned i = 0; i < sizeof changes / sizeof *changes; i++) {
        listed(lib);
        le(lib + changes[i].at, changes[i].v, changes[i].bytes);
        int ok = hv_metallib_ok(lib, SIZE);
        if (ok != changes[i].ok) printf("  %llu at %u\n", (unsigned long long)changes[i].v, changes[i].at);
        CHECK(ok == changes[i].ok);
    }
    /* Functions that all name the same large metadata: not read once for each */
    enum { MANY = 100000, LARGE = 4 << 20 };
    size_t info = LIST + 4 + (size_t)MANY * EACH, len = info + LARGE + 8;
    uint8_t *big = guarded(len);
    header(big, len, LIST, (uint64_t)MANY * EACH, len, 0);
    le(big + 40, info, 8), le(big + 48, LARGE, 8), le(big + 56, info + LARGE, 8), le(big + 64, 8, 8), le(big + LIST, MANY, 4);
    listed(lib);
    le(lib + SIZE_AT + 6, 0, 8);
    for (size_t k = 0; k < MANY; k++) memcpy(big + LIST + 4 + k * EACH, lib + LIST + 4, EACH);
    size_t at = info + 4;
    for (; at + 10 <= info + LARGE; at += 6) tag(big + at, "NONE", 0);
    memcpy(big + at, "ENDT", 4), le(big + info + LARGE, 8, 4), memcpy(big + info + LARGE + 4, "ENDT", 4);
    CHECK(!hv_metallib_ok(big, len));
    le(big + LIST, 1, 4);
    CHECK(hv_metallib_ok(big, len));
}

int main(void) {
    alarm(60); /* a read that does not end fails the test */
    test_whole();
    test_shared_module();
    test_overlapping_modules();
    test_function_list();
    test_string_count();
    test_version_nodes();
    test_nested_blockinfo();
    test_empty_elements();
    test_lists();
    if (failures) { fprintf(stderr, "%d checks failed\n", failures); return 1; }
    printf("metallib bounds: ok\n");
    return 0;
}
